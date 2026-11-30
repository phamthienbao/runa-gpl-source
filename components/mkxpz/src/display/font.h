/*
** font.h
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

#ifndef FONT_H
#define FONT_H

#include "etc.h"
#include "util.h"

#include <vector>
#include <string>

struct SDL_RWops;
struct _TTF_Font;
struct Config;

struct SharedFontStatePrivate;

class SharedFontState
{
public:
	SharedFontState(const Config &conf);
	~SharedFontState();

	/* Called from FileSystem during font cache initialization
	 * (when "Fonts/" is scanned for available assets).
	 * 'ops' is an opened handle to a possible font file,
	 * 'filename' is the corresponding path */
	void initFontSetCB(SDL_RWops &ops,
	                   const std::string &filename);

	/* Runa: H5 (XP perf audit 2026-07-23) -- style added so distinct
	 * bold/italic combos of the same family+size+outline get their
	 * own pooled TTF_Font* -- see patch #41 in build-mkxpz.sh. */
	_TTF_Font *getFont(std::string family,
	                   int size, float hiresMult, int outline_size = 0,
	                   int style = 0);

	bool fontPresent(std::string family) const;

	/* Runa: resolves the font actually used to render a specific piece of
	 * text, not just a family name in isolation. Windows/GDI font-name
	 * substitution (fontSubs) assumes any resolved family has "reasonable"
	 * Unicode coverage, which doesn't hold on iOS -- a resolved family can
	 * be real, present, and still lack glyphs for the text actually being
	 * drawn (e.g. a Chinese fan-translation that keeps RGSS's own stock
	 * Japanese-only default font, or any family missing from the
	 * substitution table). Behaves exactly like getFont() (same pooling,
	 * same result) whenever the family it resolves to already covers every
	 * codepoint in utf8Text or the config's fontFallbackChain is empty; only
	 * consults the fallback chain -- picking whichever candidate covers the
	 * most of the SPECIFIC codepoints the primary resolution is missing --
	 * when the primary resolution actually falls short. Never a worse
	 * result than getFont() would have given. */
	_TTF_Font *getFontForText(std::string family,
	                          int size, float hiresMult, int outline_size,
	                          int style, const std::string &utf8Text);

	static _TTF_Font *openBundled(int size);
    void setDefaultFontFamily(const std::string &family);

	/* Runa: H9 (setText perf investigation, 2026-07-29) -- unique,
	 * never-reused ID for this instance, incremented each time a
	 * SharedFontState is constructed. Lets a TTF_Font*-keyed cache
	 * elsewhere (Bitmap::textSize) detect and invalidate itself across
	 * a font-pool teardown/rebuild (e.g. switching played games within
	 * one app process), since a closed font's heap address can be
	 * reused by an unrelated font in the next session. */
	unsigned long generation() const;

private:
	SharedFontStatePrivate *p;
};

struct FontPrivate;

class Font
{
public:
	static bool doesExist(const char *name);

	Font(const std::vector<std::string> *names = 0,
	     int size = 0);

	/* Clone constructor */
	Font(const Font &other);

	~Font();

	const Font &operator=(const Font &o);

	int getSize() const;
	void setSize(int value, bool checkIllegal=true);
	void setHiresMult(float value);

	DECL_ATTR( Bold,     bool   )
	DECL_ATTR( Italic,   bool   )
	DECL_ATTR( Color,    Color& )
	DECL_ATTR( Shadow,   bool   )
	DECL_ATTR( Outline,  bool   )
	DECL_ATTR( OutColor, Color& )

	DECL_ATTR_STATIC( DefaultSize,     int    )
	DECL_ATTR_STATIC( DefaultBold,     bool   )
	DECL_ATTR_STATIC( DefaultItalic,   bool   )
	DECL_ATTR_STATIC( DefaultColor,    Color& )
	DECL_ATTR_STATIC( DefaultShadow,   bool   )
	DECL_ATTR_STATIC( DefaultOutline,  bool   )
	DECL_ATTR_STATIC( DefaultOutColor, Color& )

	/* There is no point in providing getters for these,
	 * as the bindings will always return the stored native
	 * string/array object anyway. It's impossible to mirror
	 * in the C++ core.
	 * The core object picks the first existing name from the
	 * passed array and stores it internally (same for default). */
	void setName(const std::vector<std::string> &names);
	static void setDefaultName(const std::vector<std::string> &names,
	                           const SharedFontState &sfs);

	static const std::vector<std::string> &getInitialDefaultNames();
    bool isSolid() const;

	/* Assigns heap allocated objects to object properties;
	 * using this in pure C++ will cause memory leaks
	 * (ie. only to be used in GCed language bindings) */
	void initDynAttribs();
	static void initDefaultDynAttribs();

	static void initDefaults(const SharedFontState &sfs);

	/* internal */
	_TTF_Font *getSdlFont(int outline_size);

	/* Runa: like getSdlFont(), but additionally checks that the resolved
	 * font actually has glyphs for `text` and escalates to the engine's
	 * font-fallback chain if not -- see SharedFontState::getFontForText().
	 * Deliberately NOT cached on the Font instance (unlike sdlFont/
	 * sdlFontOutline above): the same Font object is routinely reused to
	 * draw many different strings, so which font is "correct" can change
	 * every call. Cheap to call repeatedly regardless, since the
	 * underlying resolution is pool-backed (SharedFontState::getFont). */
	_TTF_Font *getSdlFontForText(const char *text, int outline_size);

private:
	FontPrivate *p;
};

#endif // FONT_H
