/*
** font.cpp
**
** This file is part of mkxp.
**
** Copyright (C) 2013 - 2021 Amaryllis Kulla <ancurio@mapleshrine.eu>
**
** mkxp is free software: you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation, either version 2 of the License, or
** (at your option) any later version.
**
** mkxp is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "font.h"

#include "sharedstate.h"
#include "filesystem.h"
#include "exception.h"
#include "boost-hash.h"
#include "util.h"
#include "config.h"
#include "encoding.h"

#include "debugwriter.h"

#include <string>
#include <utility>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <unordered_map>

#ifdef MKXPZ_BUILD_XCODE
#include "filesystem/filesystem.h"
#endif

#include <SDL_ttf.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_TABLES_H
#include FT_TRUETYPE_IDS_H

#ifndef MKXPZ_BUILD_XCODE
#ifndef MKXPZ_CJK_FONT
#include "liberation.ttf.xxd"
#else
#include "wqymicrohei.ttf.xxd"
#endif


#ifndef MKXPZ_CJK_FONT
#define BUNDLED_FONT liberation
#else
#define BUNDLED_FONT wqymicrohei
#endif

#define BUNDLED_FONT_DECL(FONT) \
	extern unsigned char ___assets_##FONT##_ttf[]; \
	extern unsigned int ___assets_##FONT##_ttf_len;

BUNDLED_FONT_DECL(liberation)

#define BUNDLED_FONT_D(f) ___assets_## f ##_ttf
#define BUNDLED_FONT_L(f) ___assets_## f ##_ttf_len

// Go fuck yourself CPP
#define BNDL_F_D(f) BUNDLED_FONT_D(f)
#define BNDL_F_L(f) BUNDLED_FONT_L(f)

#endif

/* Dirty hack to get the FT_Face.
 * SDL_ttf will probably never move it from the beginning of the struct. */
#define TTF_FONT_TO_FT_FACE(font) (*reinterpret_cast<FT_Face *>(font))

static SDL_RWops *openBundledFont()
{
#ifndef MKXPZ_BUILD_XCODE
    return SDL_RWFromConstMem(BNDL_F_D(BUNDLED_FONT), BNDL_F_L(BUNDLED_FONT));
#else
    return SDL_RWFromFile(mkxp_fs::getPathForAsset("Fonts/liberation", "ttf").c_str(), "rb");
#endif
}


/* <name, size> */
typedef std::pair<std::string, int> FontSizeKey;
/* <name, ppem> */
typedef std::pair<std::string, int> FontPPEMKey;

struct FontSet
{
	/* 'Regular' style */
	std::string regular;

	/* Any other styles (used in case no 'Regular' exists) */
	std::string other;

	/* 'Regular' style obtained via SFNT */
	std::string sfnt_regular;

	/* Any other styles obtained via SFNT */
	std::string sfnt_other;

	const std::string *operator->() const noexcept
	{
		if (!sfnt_regular.empty())
			return &sfnt_regular;
		if (!sfnt_other.empty())
			return &sfnt_other;
		if (!regular.empty())
			return &regular;
		return &other;
	}
};

struct SharedFontStatePrivate
{
	/* Maps: font family name, To: substituted family name,
	 * as specified via configuration file / arguments */
	BoostHash<std::string, std::string> subs;

	/* Maps: font family name, To: set of physical
	 * font filenames located in "Fonts/" */
	BoostHash<std::string, FontSet> sets;

	/* Pool of font size to ppem values */
	BoostHash<FontSizeKey, int> size_to_ppem;

	/* Pool of already opened fonts; once opened, they are reused
	 * and never closed until the termination of the program. Runa:
	 * H5 (XP perf audit 2026-07-23) -- widened from 2 to 8 slots,
	 * see patch #41 in build-mkxpz.sh: 2 outline states x 4 bold/
	 * italic style combos, so distinct style variants of the same
	 * family+ppem+outline get their own dedicated TTF_Font*
	 * instead of sharing and repeatedly re-toggling
	 * TTF_SetFontStyle on one handle. */
	BoostHash<FontPPEMKey, std::array<TTF_Font*, 8>> ppem_to_font;
    
    /* Internal default font family that is used anytime an
     * empty/invalid family is requested */
    std::string defaultFamily;

	float fontScale;
	bool fontKerning;
	int fontHinting;

	/* Runa: H9 (setText perf investigation, 2026-07-29) -- unique,
	 * never-reused ID for this SharedFontState instance. Despite the
	 * comment above ("never closed until the termination of the
	 * program"), Runa can construct/destroy a SharedFontState once per
	 * played game session within the same process (RgssEngineHost
	 * start/stop, no app restart) -- ~SharedFontState() TTF_CloseFonts
	 * every pooled handle, and the next session's freshly-opened fonts
	 * can land at a reused heap address. Any cache keyed on a bare
	 * TTF_Font* (e.g. Bitmap::textSize's space-width cache) needs this
	 * generation folded in, or invalidated on change, to avoid
	 * silently returning a stale value for an unrelated font in a
	 * later session. */
	unsigned long generation;

	/* Runa: ordered candidate family names for getFontForText()'s
	 * glyph-coverage fallback (see font.h). Lowercased at construction to
	 * match every other family-name comparison in this file. Empty unless
	 * the launcher populates Config::fontFallbackChain (iOS only, as of
	 * this writing). */
	std::vector<std::string> fallbackChain;

	/* Runa: patch #78 (RUNA-724, "Use device font"). When the launcher
	 * sets RUNA_TEXT_FONT_FAMILY, getFont() answers EVERY family with this
	 * one: a game font whose glyphs for the translated script are BLANK
	 * claims those characters, so the glyph-coverage fallback never steps
	 * in. Lowercased; empty = off. Checked against `sets` once, on first
	 * use (the Fonts/ scan runs after construction): a family nothing
	 * registered is dropped, and every font stays the game's own. */
	std::string forcedFamily;
	bool forcedChecked;
};

static unsigned long g_nextFontStateGeneration = 1;

SharedFontState::SharedFontState(const Config &conf)
{
	p = new SharedFontStatePrivate;
	p->generation = g_nextFontStateGeneration++;

	/* Parse font substitutions */
	for (size_t i = 0; i < conf.fontSubs.size(); ++i)
	{
		const std::string &raw = conf.fontSubs[i];
		size_t sepPos = raw.find_first_of('>');

		if (sepPos == std::string::npos)
			continue;

		std::string from = raw.substr(0, sepPos);
		std::string to   = raw.substr(sepPos+1);

		p->subs.insert(from, to);
	}
	
	p->fontScale = conf.fontScale;
	if (p->fontScale < 0.1f)
	{
		p->fontScale = 1.0f;
	}
	p->fontKerning = conf.fontKerning;
	p->fontHinting = conf.fontHinting;

	p->forcedChecked = false;
	if (const char *forced = getenv("RUNA_TEXT_FONT_FAMILY"))
	{
		p->forcedFamily = forced;
		std::transform(p->forcedFamily.begin(), p->forcedFamily.end(),
			p->forcedFamily.begin(), [](unsigned char c){ return std::tolower(c); });
	}

	for (size_t i = 0; i < conf.fontFallbackChain.size(); ++i)
	{
		std::string name = conf.fontFallbackChain[i];
		std::transform(name.begin(), name.end(), name.begin(),
			[](unsigned char c){ return std::tolower(c); });
		p->fallbackChain.push_back(name);
	}
}

unsigned long SharedFontState::generation() const
{
	return p->generation;
}

SharedFontState::~SharedFontState()
{
	BoostHash<FontPPEMKey, std::array<TTF_Font*, 8>>::const_iterator iter;
	for (iter = p->ppem_to_font.cbegin(); iter != p->ppem_to_font.cend(); ++iter)
	{
		for (int i=0; i < iter->second.size(); i++)
			if (iter->second[i] != 0)
				TTF_CloseFont(iter->second[i]);
	}

	delete p;
}

static std::string decodeSfntName(const FT_SfntName &aname)
{
	std::string str = std::string((const char *)aname.string, (size_t)aname.string_len);
	if ((aname.platform_id == TT_PLATFORM_MICROSOFT && aname.encoding_id == TT_MS_ID_UNICODE_CS) || aname.platform_id == TT_PLATFORM_APPLE_UNICODE)
		try
		{
			str = Encoding::convertString(str, "UTF-16BE");
		} catch (Exception)
		{}
	else if (aname.platform_id == TT_PLATFORM_MICROSOFT && aname.encoding_id == TT_MS_ID_UCS_4)
		try
		{
			str = Encoding::convertString(str, "UTF-32BE");
		} catch (Exception)
		{}
	return str;
}

void SharedFontState::initFontSetCB(SDL_RWops &ops,
                                    const std::string &filename)
{
	TTF_Font *font = TTF_OpenFontRW(&ops, 0, 0);

	if (!font)
		return;

	std::string family = TTF_FontFaceFamilyName(font);
	std::string style = TTF_FontFaceStyleName(font);

	std::transform(family.begin(), family.end(), family.begin(),
		[](unsigned char c){ return std::tolower(c); });

	FontSet &set = p->sets[family];

	if (style == "Regular" && set.regular.empty())
		set.regular = filename;
	else if (style != "Regular" && set.other.empty())
		set.other = filename;

	FT_Face face = TTF_FONT_TO_FT_FACE(font);

	if (FT_IS_SFNT(face))
	{
		std::unordered_map<uint32_t, std::pair<std::string, std::string>> name_map;

		for (unsigned int i = 0, name_count = FT_Get_Sfnt_Name_Count(face); i < name_count; ++i)
		{
			FT_SfntName aname;
			if (FT_Get_Sfnt_Name(face, i, &aname))
				continue;
			uint32_t key = aname.platform_id;
			key <<= 16;
			key |= aname.language_id;
			switch (aname.name_id)
			{
				case TT_NAME_ID_FONT_FAMILY:
					name_map[key].first = decodeSfntName(aname);
					break;
				case TT_NAME_ID_FONT_SUBFAMILY:
					name_map[key].second = decodeSfntName(aname);
					break;
			}
		}

		for (const auto &entry : name_map)
		{
			const std::string &sfnt_family_raw = entry.second.first;
			const std::string &sfnt_style = entry.second.second;
			if (sfnt_family_raw.empty())
				continue;

			std::string sfnt_family(sfnt_family_raw);

			std::transform(sfnt_family.begin(), sfnt_family.end(), sfnt_family.begin(),
				[](unsigned char c){ return std::tolower(c); });

			FontSet &set = p->sets[sfnt_family];

			if (sfnt_style == "Regular" && set.sfnt_regular.empty())
				set.sfnt_regular = filename;
			else if (sfnt_style != "Regular" && set.sfnt_other.empty())
				set.sfnt_other = filename;
		}
	}

	TTF_CloseFont(font);
}

// https://github.com/wine-mirror/wine/blob/dc34fef45d491516fa8eaee45b2ae40faa7b0bfe/dlls/win32u/freetype.c

/* The following code was derived from Wine to emulate
 * Windows's font size selection behavior. */
 
/* We're not currently using yMax and yMin for anything,
 * but it could be useful later. */
typedef struct {
	TTF_Font *font;
	int ppem;
	short yMax;
	short yMin;
} Font_Container;

#define BYTE uint8_t
#define WORD uint16_t
#define DWORD uint32_t
#define UINT unsigned int
#define SHORT short
#define USHORT unsigned short
#define GDI_ERROR ~0u

#define MS_MAKE_TAG(ch0, ch1, ch2, ch3)                                                 \
                    ((uint32_t)(uint8_t)(ch0) | ((uint32_t)(uint8_t)(ch1) << 8) |       \
                    ((uint32_t)(uint8_t)(ch2) << 16) | ((uint32_t)(uint8_t)(ch3) << 24))
#define MS_VDMX_TAG MS_MAKE_TAG('V', 'D', 'M', 'X')

/* Wine's code suggests the tables are stored in big endian format. */
#define RTLUSHORTBYTESWAP(x) (uint16_t)((x >> 8) | (x << 8))
#define RTLULONGBYTESWAP(x) (((uint32_t)RTLUSHORTBYTESWAP((uint16_t)x) << 16) | RTLUSHORTBYTESWAP((uint16_t)(x >> 16)))

#if SDL_BYTEORDER == SDL_BIG_ENDIAN
#define GET_BE_WORD(x) (x)
#else
#define GET_BE_WORD(x) RTLUSHORTBYTESWAP(x)
#endif

static unsigned int freetype_get_font_data( Font_Container *font, uint32_t table,
                                            unsigned int offset, void *buf, unsigned int cbData)
{
	FT_Face ft_face = *(reinterpret_cast<FT_Face *>( font->font ));
	FT_ULong len;
	FT_Error err;

	if (!FT_IS_SFNT(ft_face)) return GDI_ERROR;

	if(!buf)
		len = 0;
	else
		len = cbData;

	/* MS tags differ in endianness from FT ones */
	table = RTLULONGBYTESWAP( table );

	/* make sure value of len is the value freetype says it needs */
	if (buf && len)
	{
		FT_ULong needed = 0;
		err = FT_Load_Sfnt_Table(ft_face, table, offset, NULL, &needed);
		if(!err && needed < len)
			len = needed;
	}
	err = FT_Load_Sfnt_Table(ft_face, table, offset, (FT_Byte*)buf, &len);
	if (err) /* Can't find table */
		return GDI_ERROR;
	return (int)len;
}

typedef struct {
	uint16_t version;
	uint16_t numRecs;
	uint16_t numRatios;
} VDMX_Header;

typedef struct {
	uint8_t bCharSet;
	uint8_t xRatio;
	uint8_t yStartRatio;
	uint8_t yEndRatio;
} Ratios;

typedef struct {
	uint16_t recs;
	uint8_t startsz;
	uint8_t endsz;
} VDMX_group;

typedef struct {
	uint16_t yPelHeight;
	uint16_t yMax;
	uint16_t yMin;
} VDMX_vTable;

static int load_VDMX(Font_Container *font, int height)
{
	VDMX_Header hdr;
	VDMX_group group;
	uint8_t devXRatio, devYRatio;
	unsigned short numRatios;
	unsigned int result, offset = -1;
	int i, ppem = 0;

	result = freetype_get_font_data(font, MS_VDMX_TAG, 0, &hdr, sizeof(hdr));

	if(result == GDI_ERROR) /* no vdmx table present, use linear scaling */
		return ppem;

	/* FIXME: need the real device aspect ratio */
	devXRatio = 1;
	devYRatio = 1;

	numRatios = GET_BE_WORD(hdr.numRatios);

	for(i = 0; i < numRatios; i++) {
		Ratios ratio;

		offset = sizeof(hdr) + (i * sizeof(Ratios));
		freetype_get_font_data(font, MS_VDMX_TAG, offset, &ratio, sizeof(Ratios));
		offset = -1;

		if (!ratio.bCharSet)
			continue;

		if((ratio.xRatio == 0 &&
			ratio.yStartRatio == 0 &&
			ratio.yEndRatio == 0) ||
		   (devXRatio == ratio.xRatio &&
			devYRatio >= ratio.yStartRatio &&
			devYRatio <= ratio.yEndRatio))
		{
			uint16_t group_offset;

			offset = sizeof(hdr) + numRatios * sizeof(ratio) + i * sizeof(group_offset);
			freetype_get_font_data(font, MS_VDMX_TAG, offset, &group_offset, sizeof(group_offset));
			offset = GET_BE_WORD(group_offset);
			break;
		}
	}

	if(offset == -1) return 0;

	if(freetype_get_font_data(font, MS_VDMX_TAG, offset, &group, sizeof(group)) != GDI_ERROR) {
		uint16_t recs;
		std::vector<VDMX_vTable> vTable;

		recs = GET_BE_WORD(group.recs);

		vTable.resize(recs);
		result = freetype_get_font_data(font, MS_VDMX_TAG, offset + sizeof(group), &vTable[0], recs * sizeof(VDMX_vTable));
		if(result == GDI_ERROR) /* Failed to retrieve vTable */
			return 0;

		for(i = 0; i < recs; i++) {
			VDMX_vTable &entry = vTable[i];
			short yMax = GET_BE_WORD(entry.yMax);
			short yMin = GET_BE_WORD(entry.yMin);
			ppem = GET_BE_WORD(entry.yPelHeight);

			if(yMax + -yMin == height) {
				font->yMax = yMax;
				font->yMin = yMin;
				break;
			}
			if(yMax + -yMin > height) {
				if(--i < 0) {
					ppem = 0;
					return 0; /* failed */
				}
				VDMX_vTable &entry = vTable[i];
				font->yMax = GET_BE_WORD(entry.yMax);
				font->yMin = GET_BE_WORD(entry.yMin);
				ppem = GET_BE_WORD(entry.yPelHeight);
				break;
			}
		}
		if(!font->yMax) /* ppem not found for height */
			ppem = 0;
	}

	return ppem;
}

/* Some fonts have large usWinDescent values, as a result of storing signed short
   in unsigned field. That's probably caused by sTypoDescent vs usWinDescent confusion in
   some font generation tools. */
static inline USHORT get_fixed_windescent(USHORT windescent)
{
    return abs((SHORT)windescent);
}

static int calc_ppem_for_height(Font_Container *font, int height)
{
	FT_Face ft_face = *(reinterpret_cast<FT_Face *>( font->font ));
	TT_OS2 *pOS2;
	TT_HoriHeader *pHori;

	int ppem;
	const int MAX_PPEM = (1 << 16) - 1;

	pOS2 = (TT_OS2 *)FT_Get_Sfnt_Table(ft_face, FT_SFNT_OS2);
	pHori = (TT_HoriHeader *)FT_Get_Sfnt_Table(ft_face, FT_SFNT_HHEA);

	if(height == 0)
		height = 16;

	/* Calc. height of EM square:
	 *
	 * For +ve lfHeight we have
	 * lfHeight = (winAscent + winDescent) * ppem / units_per_em
	 * Re-arranging gives:
	 * ppem = units_per_em * lfheight / (winAscent + winDescent)
	 *
	 * For -ve lfHeight we have
	 * |lfHeight| = ppem
	 * [i.e. |lfHeight| = (winAscent + winDescent - il) * ppem / units_per_em
	 * with il = winAscent + winDescent - units_per_em]
	 *
	 */

	if(height > 0) {
		USHORT windescent = get_fixed_windescent(pOS2->usWinDescent);
		int units;

		if(pOS2->usWinAscent + windescent == 0)
		{
			font->yMax = pHori->Ascender;
			font->yMin = pHori->Descender;
			units = pHori->Ascender - pHori->Descender;
		} else {
			font->yMax = pOS2->usWinAscent;
			font->yMin = -windescent;
			units = pOS2->usWinAscent + windescent;
		}
		ppem = (int)FT_MulDiv(ft_face->units_per_EM, height, units);

		/* If rounding ends up getting a font exceeding height, choose a smaller ppem */
		if(ppem > 1 && FT_MulDiv(units, ppem, ft_face->units_per_EM) > height)
			--ppem;

		if(ppem > MAX_PPEM) {
			//WARN("Ignoring too large height %d, ppem %d\n", height, ppem);
			ppem = 1;
		}
	}
	else if(height >= -MAX_PPEM)
		ppem = -height;
	else {
		//WARN("Ignoring too large height %d\n", height);
		ppem = 1;
	}

	return ppem;
}
/* /wine */

_TTF_Font *SharedFontState::getFont(std::string family,
                                    int size, float hiresMult, int outline_size,
                                    int style)
{
	std::transform(family.begin(), family.end(), family.begin(),
		[](unsigned char c){ return std::tolower(c); });

	if (family.empty())
		family = p->defaultFamily;

	/* Check for substitutions */
	if (p->subs.contains(family))
		family = p->subs[family];

	/* Runa: patch #78 -- see SharedFontStatePrivate::forcedFamily. */
	if (!p->forcedFamily.empty())
	{
		if (!p->forcedChecked)
		{
			p->forcedChecked = true;
			if (!p->sets.contains(p->forcedFamily) || p->sets[p->forcedFamily]->empty())
			{
				Debug() << "Runa patch #78: forced font family not registered, ignored:"
				        << p->forcedFamily;
				p->forcedFamily.clear();
			}
		}
		if (!p->forcedFamily.empty())
			family = p->forcedFamily;
	}

	/* Find out if the font asset exists */
	const FontSet &req = p->sets[family];

	if (req->empty())
	{
		/* Doesn't exist; use built-in font */
		family = "";
	}

	FontSizeKey key(family, size);

	TTF_Font *font;
	int &ppem = p->size_to_ppem[key];
	int ppemMult;
	
	/* Runa: H5 (XP perf audit 2026-07-23) -- see patch #41 in
	 * build-mkxpz.sh. Slot 0-7: bits 1-2 select the bold/italic
	 * style combo (matches Font::getSdlFont's TTF_STYLE_BOLD/
	 * ITALIC bit values), bit 0 selects outlined vs not. */
	int slot = ((style & 3) << 1) | (outline_size ? 1 : 0);

	if (ppem != 0)
	{
		ppemMult = std::max<int>(ppem * hiresMult, 1);
		auto &group = p->ppem_to_font[FontPPEMKey(family, ppemMult)];
		font = group[slot];
		
		if (font)
		{
			if(outline_size && TTF_GetFontOutline(font) != outline_size)
				TTF_SetFontOutline(font, outline_size);
			return font;
		}
	}
	
	/* Not in pool; open new handle */
	SDL_RWops *ops;

	if (family.empty())
	{
		/* Built-in font */
		ops = openBundledFont();
	}
	else
	{
		/* Use 'other' path as alternative in case
		 * we have no 'regular' styled font asset */
		const char *path = req->c_str();

		ops = SDL_AllocRW();
		try{
			shState->fileSystem().openReadRaw(*ops, path, true);
		} catch (const Exception &e) {
			SDL_FreeRW(ops);
			p->size_to_ppem.remove(key);
			throw e;
		}
	}

	/* Try to compute the size the same way Windows does. */
	font = TTF_OpenFontRW(ops, 1, 0);

	if (font)
	{
		FT_Face face = TTF_FONT_TO_FT_FACE(font);
		/* This is should always be true, but we may as well check... */
		if (FT_IS_SCALABLE( face ))
		{
			if (ppem == 0)
			{
				Font_Container c = { 0 };
				c.font = font;
				c.ppem = load_VDMX(&c, size);
				if (!c.ppem)
					c.ppem = calc_ppem_for_height( &c, size );

				ppem = std::max<int>(c.ppem * p->fontScale, 1);
				ppemMult = std::max<int>(ppem * hiresMult, 1);
			}
			if (TTF_SetFontSize(font, ppemMult))
			{
				TTF_CloseFont(font);
				font = 0;
			}
		} else {
			/* Someone must have renamed a non-scalable font file to ttf or otf.
			 * Wine has a scaling setup for these, but I'll just fall back to
			 * the mkxp method for now. */
			if (ppem == 0)
			{
				ppem = std::max<int>(size * p->fontScale, 5);
				ppemMult = std::max<int>(ppem * hiresMult, 1);
			}
			if (TTF_SetFontSize(font, ppemMult))
			{
				TTF_CloseFont(font);
				font = 0;
			}
		}
		if (font)
		{
			/* RGSS doesn't use font hinting */
			TTF_SetFontHinting(font, p->fontHinting);
		}
	}
	
	if (!font)
	{
		p->size_to_ppem.remove(key);
		throw Exception(Exception::SDLError, "%s", SDL_GetError());
	}
	
	auto &group = p->ppem_to_font[FontPPEMKey(family, std::max<int>(ppem * hiresMult, 1))];
	if(outline_size == 0)
	{
		group[slot] = font;
	} else {
		if(TTF_GetFontOutline(font) != outline_size)
			TTF_SetFontOutline(font, outline_size);
		group[slot] = font;
	}
	
	if (!p->fontKerning)
		TTF_SetFontKerning(font, 0);
	
	return font;
}

bool SharedFontState::fontPresent(std::string family) const
{
	std::transform(family.begin(), family.end(), family.begin(),
		[](unsigned char c){ return std::tolower(c); });

	/* Check for substitutions */
	if (p->subs.contains(family))
		family = p->subs[family];

	const FontSet &set = p->sets[family];

	return !set->empty();
}

/* Runa: decodes one UTF-8 codepoint starting at *s and advances *s past it;
 * returns 0 at end of string. A malformed lead/continuation byte is skipped
 * one byte at a time rather than treated as fatal -- this backs a
 * best-effort glyph-coverage probe (getFontForText below), not a
 * validating decoder, and no text ever reaches this file that isn't
 * already valid UTF-8 by the time RGSS hands it to Bitmap#draw_text. */
static uint32_t nextCodepoint(const char **s)
{
	const unsigned char *p = reinterpret_cast<const unsigned char *>(*s);

	while (*p)
	{
		unsigned char lead = *p;
		int len;
		uint32_t cp;

		if ((lead & 0x80) == 0x00)      { len = 1; cp = lead; }
		else if ((lead & 0xE0) == 0xC0) { len = 2; cp = lead & 0x1F; }
		else if ((lead & 0xF0) == 0xE0) { len = 3; cp = lead & 0x0F; }
		else if ((lead & 0xF8) == 0xF0) { len = 4; cp = lead & 0x07; }
		else { ++p; continue; }

		bool valid = true;
		for (int i = 1; i < len; ++i)
		{
			if ((p[i] & 0xC0) != 0x80) { valid = false; break; }
			cp = (cp << 6) | (p[i] & 0x3F);
		}

		if (!valid)
		{
			++p;
			continue;
		}

		*s = reinterpret_cast<const char *>(p + len);
		return cp;
	}

	*s = reinterpret_cast<const char *>(p);
	return 0;
}

_TTF_Font *SharedFontState::getFontForText(std::string family,
                                           int size, float hiresMult, int outline_size,
                                           int style, const std::string &utf8Text)
{
	_TTF_Font *primary = getFont(family, size, hiresMult, outline_size, style);

	if (p->fallbackChain.empty())
		return primary;

	/* Runa: pure-ASCII fast path (XP runtime perf audit 2026-08-02).
	 * The missing-glyph scan below skips every codepoint < 0x80
	 * ("if (cp < 0x80) continue;"), so for a string with no non-ASCII
	 * bytes `missing` is provably always empty and this function always
	 * returns `primary` -- the fallback chain is never consulted and the
	 * memo below never influences the answer. Detecting that case up
	 * front with a byte scan skips, per call: the familyLower copy +
	 * tolower transform, four std::to_string temporaries, the cacheKey
	 * concatenation (a heap allocation for any realistic family name),
	 * hashing that key over the ENTIRE text, and the map lookup/insert.
	 *
	 * This is the hottest text path in the engine, not a rare one:
	 * Font::getSdlFontForText() routes every Bitmap#draw_text (three
	 * times: body font, textSize() pre-measurement, outline font) and
	 * every Bitmap#text_size through here, and Essentials'
	 * shared getFormattedText/resizeToFit word-wrap calls Bitmap#text_size
	 * once per character of every string it lays out, for every window
	 * redraw -- so a single menu page costs thousands of calls.
	 *
	 * Equivalence for valid UTF-8 is exact: every codepoint >= 0x80
	 * encodes with all bytes >= 0x80, so "no byte has bit 7 set" implies
	 * "no codepoint >= 0x80". For malformed input, a stray byte >= 0x80
	 * simply fails this check and falls through to the unchanged slow
	 * path, which nextCodepoint() then skips exactly as it does today --
	 * so behavior is unchanged there too, not merely approximated. */
	{
		const unsigned char *b =
			reinterpret_cast<const unsigned char *>(utf8Text.c_str());
		const unsigned char *end = b + utf8Text.size();
		const unsigned char *scan = b;

		while (scan != end && !(*scan & 0x80))
			++scan;

		if (scan == end)
			return primary;
	}

	std::string familyLower = family;
	std::transform(familyLower.begin(), familyLower.end(), familyLower.begin(),
		[](unsigned char c){ return std::tolower(c); });

	/* Runa: perf fix (2026-07-31) -- callers that measure-then-render the
	 * same string (Bitmap::drawText() calls this once for its own outline
	 * pass and once via textSize() for pre-measurement, and Essentials'
	 * shared resizeToFit/getFormattedText text layout does exactly that
	 * per window) hit the missing-glyph scan below with an IDENTICAL
	 * (family, size, style, text) tuple every time. That scan decodes
	 * every codepoint and, for any non-ASCII character the primary font
	 * doesn't cover, probes candidate fallback fonts via
	 * TTF_GlyphIsProvided32 -- a real FreeType glyph-table lookup, not a
	 * cheap comparison. For accented/non-Latin text (e.g. Spanish area
	 * names) this reruns the full fallback resolution 2-3x per on-screen
	 * string. Cache the resolved font by VALUE (never by pointer --
	 * SharedFontState's own font pool can close and reopen a TTF_Font* at
	 * a reused address, both on LRU eviction within one session and via a
	 * session restart reusing the same heap addresses) and gate by
	 * generation() so a restarted RGSS session (game A -> Library -> game B,
	 * same process) can never read a stale pointer, matching the pattern
	 * already used by Bitmap::textSize()'s spaceWidthCache. */
	static std::unordered_map<std::string, _TTF_Font*> fallbackCache;
	static unsigned long fallbackCacheGeneration = 0;
	unsigned long curGen = generation();
	if (curGen != fallbackCacheGeneration) {
		fallbackCache.clear();
		fallbackCacheGeneration = curGen;
	}
	/* Runa: bound this memo (XP runtime perf audit 2026-08-02). The key
	 * embeds the ENTIRE text, so as originally written this map gained a
	 * permanent entry for every distinct string the game ever drew and
	 * was only ever cleared on an RGSS session change -- unbounded for
	 * the life of a session. A dialogue-heavy game (or any battle UI
	 * redrawing per-frame numbers: HP values, damage, timers) generates
	 * tens of thousands of distinct keys, each holding a heap-allocated
	 * std::string plus node overhead, and each power-of-two growth step
	 * forces a rehash of every key already stored -- an O(n) stall that
	 * lands on one arbitrary frame with no warning, which is exactly the
	 * "intermittent freeze" shape being investigated. Capping it keeps
	 * the property that actually matters (the strings currently on
	 * screen stay memoized between the measure and render passes of the
	 * same redraw) while making both memory and worst-case rehash cost
	 * O(1) in session length. Clearing is always safe: this is pure
	 * memoization of a deterministic function of the key, so a discarded
	 * entry costs one recomputation and can never yield a wrong font. */
	static const size_t fallbackCacheMax = 1024;
	if (fallbackCache.size() >= fallbackCacheMax)
		fallbackCache.clear();
	std::string cacheKey = familyLower;
	cacheKey += '\x1F'; cacheKey += std::to_string(size);
	cacheKey += '\x1F'; cacheKey += std::to_string(hiresMult);
	cacheKey += '\x1F'; cacheKey += std::to_string(outline_size);
	cacheKey += '\x1F'; cacheKey += std::to_string(style);
	cacheKey += '\x1F'; cacheKey += utf8Text;
	auto cacheHit = fallbackCache.find(cacheKey);
	if (cacheHit != fallbackCache.end())
		return cacheHit->second;

	/* Distinct non-ASCII codepoints the primary resolution can't render.
	 * ASCII is skipped as both a fast path (most RGSS dialogue is
	 * translated text mixed with ASCII punctuation/numerals) and because
	 * every font reachable here covers it, so it's never what's actually
	 * missing. An empty result below is the common case and costs only
	 * this scan -- no fallback font is even opened. */
	std::vector<uint32_t> missing;
	{
		const char *s = utf8Text.c_str();
		uint32_t cp;
		while ((cp = nextCodepoint(&s)) != 0)
		{
			if (cp < 0x80)
				continue;
			if (TTF_GlyphIsProvided32(primary, cp))
				continue;
			if (std::find(missing.begin(), missing.end(), cp) == missing.end())
				missing.push_back(cp);
		}
	}

	if (missing.empty())
	{
		fallbackCache[cacheKey] = primary;
		return primary;
	}

	_TTF_Font *best = primary;
	size_t bestCovered = 0;

	for (size_t i = 0; i < p->fallbackChain.size(); ++i)
	{
		const std::string &candidate = p->fallbackChain[i];

		if (candidate == familyLower)
			continue;

		_TTF_Font *font;
		try
		{
			font = getFont(candidate, size, hiresMult, outline_size, style);
		}
		catch (const Exception &)
		{
			/* A fallback candidate that fails to open (e.g. native font
			 * copy failed this launch) just doesn't compete -- primary
			 * (or a better-covering candidate already found) still wins. */
			continue;
		}

		size_t covered = 0;
		for (size_t j = 0; j < missing.size(); ++j)
			if (TTF_GlyphIsProvided32(font, missing[j]))
				++covered;

		if (covered > bestCovered)
		{
			bestCovered = covered;
			best = font;
		}

		if (bestCovered == missing.size())
			break;
	}

	fallbackCache[cacheKey] = best;
	return best;
}

_TTF_Font *SharedFontState::openBundled(int size)
{
	SDL_RWops *ops = openBundledFont();

	return TTF_OpenFontRW(ops, 1, size);
}

void SharedFontState::setDefaultFontFamily(const std::string &family) {
    p->defaultFamily = family;
}

static bool pickExistingFontName(const std::vector<std::string> &names,
                          std::string &out,
                          const SharedFontState &sfs)
{
	/* Note: In RMXP, a names array with no existing entry
	 * results in no text being drawn at all (same for "" and []);
	 * we can't replicate this in mkxp due to the default substitute. */

	for (size_t i = 0; i < names.size(); ++i)
	{
		if (sfs.fontPresent(names[i]))
		{
			if (out == names[i])
				return false;
			out = names[i];
			return true;
		}
		else
		{
			if (i == 0)
			{
				Debug() << "Primary font not found:" << names[i];
			}
			else
			{
				Debug() << "Fallback font not found:" << names[i];
			}
		}
	}

	if (out[0] == '\0')
		return false;
	out = "";
	return true;
}


struct FontPrivate
{
	std::string name;
	int size;
	float hiresMult;
	bool bold;
	bool italic;
	bool outline;
	bool shadow;
	Color *color;
	Color *outColor;

	Color colorTmp;
	Color outColorTmp;

	static std::string defaultName;
	static int defaultSize;
	static bool defaultBold;
	static bool defaultItalic;
	static bool defaultOutline;
	static bool defaultShadow;
	static Color *defaultColor;
	static Color *defaultOutColor;

	static Color defaultColorTmp;
	static Color defaultOutColorTmp;

	static std::vector<std::string> initialDefaultNames;

	/* The actual font is opened as late as possible
	 * (when it is queried by a Bitmap), prior it is
	 * set to null */
	TTF_Font *sdlFont;
	TTF_Font *sdlFontOutline;
    
    bool isSolid;

	FontPrivate(int size)
	    : size(size),
	      hiresMult(1.0f),
	      bold(defaultBold),
	      italic(defaultItalic),
	      outline(defaultOutline),
	      shadow(defaultShadow),
	      color(&colorTmp),
	      outColor(&outColorTmp),
	      colorTmp(*defaultColor),
	      outColorTmp(*defaultOutColor),
	      sdlFont(0),
	      sdlFontOutline(0),
          isSolid(false)
	{}

	FontPrivate(const FontPrivate &other)
	    : name(other.name),
	      size(other.size),
	      hiresMult(1.0f),
	      bold(other.bold),
	      italic(other.italic),
	      outline(other.outline),
	      shadow(other.shadow),
	      color(&colorTmp),
	      outColor(&outColorTmp),
	      colorTmp(*other.color),
	      outColorTmp(*other.outColor),
	      sdlFont(other.sdlFont),
	      sdlFontOutline(other.sdlFontOutline),
          isSolid(false)
	{}

	void operator=(const FontPrivate &o)
	{
		if (size != o.size || name != o.name)
		{
			sdlFont = 0;
			sdlFontOutline = 0;
		}
		if (hiresMult == o.hiresMult)
		{
			sdlFont = sdlFont == 0 ? o.sdlFont : sdlFont;
			sdlFontOutline = sdlFontOutline == 0 ? o.sdlFontOutline : sdlFontOutline;
		}

		 name     =  o.name;
		 size     =  o.size;
		 bold     =  o.bold;
		 italic   =  o.italic;
		 outline  =  o.outline;
		 shadow   =  o.shadow;
		*color    = *o.color;
		*outColor = *o.outColor;

        isSolid = o.isSolid;
	}
};

std::string FontPrivate::defaultName     = "Arial";
int         FontPrivate::defaultSize     = 22;
bool        FontPrivate::defaultBold     = false;
bool        FontPrivate::defaultItalic   = false;
bool        FontPrivate::defaultOutline  = false; /* Inited at runtime */
bool        FontPrivate::defaultShadow   = false; /* Inited at runtime */
Color      *FontPrivate::defaultColor    = &FontPrivate::defaultColorTmp;
Color      *FontPrivate::defaultOutColor = &FontPrivate::defaultOutColorTmp;

Color FontPrivate::defaultColorTmp(255, 255, 255, 255);
Color FontPrivate::defaultOutColorTmp(0, 0, 0, 128);

std::vector<std::string> FontPrivate::initialDefaultNames;

bool Font::isSolid() const {
    return p->isSolid;
}

bool Font::doesExist(const char *name)
{
	if (!name)
		return false;

	return shState->fontState().fontPresent(name);
}

Font::Font(const std::vector<std::string> *names,
           int size)
{
	p = new FontPrivate(size ? size : FontPrivate::defaultSize);

	if (names)
		setName(*names);
	else
		p->name = FontPrivate::defaultName;
}

Font::Font(const Font &other)
{
	p = new FontPrivate(*other.p);
}

Font::~Font()
{
	delete p;
}

const Font &Font::operator=(const Font &o)
{
	*p = *o.p;

	return o;
}

void Font::setName(const std::vector<std::string> &names)
{
	if (pickExistingFontName(names, p->name, shState->fontState()))
	{
		p->sdlFont = 0;
		p->sdlFontOutline = 0;
	}
	p->isSolid = strcmp(p->name.c_str(), "") && shState->config().fontIsSolid(p->name.c_str());
}

void Font::setSize(int value, bool checkIllegal)
{
	if (p->size == value)
		return;

	/* Catch illegal values (according to RMXP) */
	if (value < 6 || value > 96) {
		if (checkIllegal) {
			throw Exception(Exception::ArgumentError, "%s", "bad value for size");
		}
	}

	p->size = value;
	p->sdlFont = 0;
	p->sdlFontOutline = 0;
}

void Font::setHiresMult(float value)
{
	if (p->hiresMult == value)
		return;

	p->hiresMult = value;
	p->sdlFont = 0;
	p->sdlFontOutline = 0;
}

static void guardDisposed() {}

DEF_ATTR_RD_SIMPLE(Font, Size, int, p->size)

DEF_ATTR_SIMPLE(Font, Bold,     bool,    p->bold)
DEF_ATTR_SIMPLE(Font, Italic,   bool,    p->italic)
DEF_ATTR_SIMPLE(Font, Shadow,   bool,    p->shadow)
DEF_ATTR_SIMPLE(Font, Outline,  bool,    p->outline)
DEF_ATTR_SIMPLE(Font, Color,    Color&, *p->color)
DEF_ATTR_SIMPLE(Font, OutColor, Color&, *p->outColor)

DEF_ATTR_SIMPLE_STATIC(Font, DefaultSize,     int,     FontPrivate::defaultSize)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultBold,     bool,    FontPrivate::defaultBold)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultItalic,   bool,    FontPrivate::defaultItalic)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultShadow,   bool,    FontPrivate::defaultShadow)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultOutline,  bool,    FontPrivate::defaultOutline)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultColor,    Color&, *FontPrivate::defaultColor)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultOutColor, Color&, *FontPrivate::defaultOutColor)

void Font::setDefaultName(const std::vector<std::string> &names,
                          const SharedFontState &sfs)
{
	pickExistingFontName(names, FontPrivate::defaultName, sfs);
}

const std::vector<std::string> &Font::getInitialDefaultNames()
{
	return FontPrivate::initialDefaultNames;
}

void Font::initDynAttribs()
{
	p->color = new Color(p->colorTmp);

	if (rgssVer >= 3)
		p->outColor = new Color(p->outColorTmp);;
}

void Font::initDefaultDynAttribs()
{
	FontPrivate::defaultColor = new Color(FontPrivate::defaultColorTmp);

	if (rgssVer >= 3)
		FontPrivate::defaultOutColor = new Color(FontPrivate::defaultOutColorTmp);
}

void Font::initDefaults(const SharedFontState &sfs)
{
	std::vector<std::string> &names = FontPrivate::initialDefaultNames;

	switch (rgssVer)
	{
	case 1 :
		// FIXME: Japanese version has "MS PGothic" instead
		names.push_back("Arial");
		break;

	case 2 :
		names.push_back("UmePlus Gothic");
		names.push_back("MS Gothic");
		names.push_back("Courier New");
		FontPrivate::defaultSize = 20;
		break;

	default:
	case 3 :
		names.push_back("VL Gothic");
		FontPrivate::defaultSize = 24;
	}

	setDefaultName(names, sfs);

	FontPrivate::defaultOutline = (rgssVer >= 3 ? true : false);
	FontPrivate::defaultShadow  = (rgssVer == 2 ? true : false);
}

_TTF_Font *Font::getSdlFont(int outline_size)
{
	_TTF_Font **font;
	if (outline_size == 0)
		font = &p->sdlFont;
	else
		font = &p->sdlFontOutline;

	/* Runa: H5 (XP perf audit 2026-07-23) -- compute style before
	 * the pool lookup below so a first-time resolution asks the
	 * pool for a handle already dedicated to this bold/italic
	 * combo -- see patch #41 in build-mkxpz.sh. Doesn't change the
	 * per-Font-instance caching itself (*font, once resolved, is
	 * still reused for the lifetime of this Font object, or until
	 * name/size/hiresMult null it back out): a single Font
	 * instance that itself toggles .bold/.italic between draws
	 * still re-sets style on its own already-cached handle every
	 * time, same as before -- this fix targets the (also common)
	 * case of multiple Font objects at the same family/size/
	 * outline but different style previously colliding on one
	 * shared pooled handle. */
	int style = TTF_STYLE_NORMAL;

	if (p->bold)
		style |= TTF_STYLE_BOLD;

	if (p->italic)
		style |= TTF_STYLE_ITALIC;

	if (!*font)
		*font = shState->fontState().getFont(p->name.c_str(),
		                                     p->size, p->hiresMult, outline_size, style);

	if(outline_size && TTF_GetFontOutline(*font) != outline_size)
		TTF_SetFontOutline(*font, outline_size);

	TTF_SetFontStyle(*font, style);

	return *font;
}

_TTF_Font *Font::getSdlFontForText(const char *text, int outline_size)
{
	int style = TTF_STYLE_NORMAL;

	if (p->bold)
		style |= TTF_STYLE_BOLD;

	if (p->italic)
		style |= TTF_STYLE_ITALIC;

	_TTF_Font *font = shState->fontState().getFontForText(p->name,
	                                     p->size, p->hiresMult, outline_size,
	                                     style, text ? text : "");

	if (outline_size && TTF_GetFontOutline(font) != outline_size)
		TTF_SetFontOutline(font, outline_size);

	TTF_SetFontStyle(font, style);

	return font;
}
