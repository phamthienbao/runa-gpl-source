/*
 ** bitmap.cpp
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

#include "bitmap.h"

#include <SDL.h>
#include <SDL_image.h>
#include <SDL_ttf.h>
#include <SDL_rect.h>
#include <SDL_surface.h>

#include <pixman.h>

#include "gl-util.h"
#include "gl-meta.h"
#include "quad.h"
#include "quadarray.h"
#include "transform.h"
#include "exception.h"

#include "sharedstate.h"
#include "glstate.h"
#include "texpool.h"
#include "shader.h"
#include "filesystem.h"
#include "font.h"
#include "eventthread.h"

#include <map>
#include <utility>
#include "graphics.h"
#include "system.h"
#include "util/util.h"

#include "debugwriter.h"

#include "sigslot/signal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include "libnsgif/libnsgif.h"
}

/* Runa patch #74 -- the "tainted" blt path without the destination copy.
 *
 * Bitmap::stretchBlt cannot use fixed-function blending: RGSS stores straight
 * (non-premultiplied) alpha and the result colour is divided by the result
 * alpha, so it draws with a shader that samples BOTH source and destination.
 * A fragment shader may not sample the texture it is rendering into, so the
 * stock path first copies the destination rect into the shared gpTexFBO and
 * samples that copy. On a tile-based GPU (every iPhone) that copy is a
 * render-target switch -- dest -> scratch -> dest -- per blt, i.e. a full
 * load/store of the destination texture twice, per 32x32 tile. Measured on
 * device (Build 317/318): a tainted blt cost 216 us against
 * 13 us for the untainted fast path, on the same quad draw. Essentials'
 * CustomTilemap redraws its whole layer-0 bitmap with 1,000-3,000 such blts
 * whenever the player scrolls past its pre-rendered window, and every 15
 * frames for animated autotiles -- outdoor maps only, since indoor maps fit
 * inside the window. That is the outdoor-map stall.
 *
 * GL_EXT_shader_framebuffer_fetch (every Apple GPU) lets the shader read the
 * destination pixel in place (gl_LastFragData[0]), so the copy and both
 * target switches disappear and consecutive blts into one bitmap stay inside
 * one render pass. The formula in bitmapBlit.frag is unchanged; only where
 * dstFrag comes from differs, so the output is the same bytes.
 *
 * runa_blt_fetch is set by the bridge (debug switch H=1 turns the path OFF
 * for an A/B on one build); the extension flag comes from gl-fun.cpp; and a
 * shader that fails to compile disables the path for the session and takes
 * the stock route, so a device without the extension is byte-identical to
 * pre-#74. NORMAL blend mode only; KGL_SUBTRACT keeps its own shader. */
extern "C" {
    int runa_blt_fetch = 1;               /* bridge: 0 = force the copy path */
    int runa_blt_fetch_failed = 0;        /* shader compile/link threw once */
    unsigned long runa_blt_fetch_calls = 0; /* tainted blts drawn via fetch */
    unsigned long runa_blt_copy_calls = 0;  /* tainted blts via gpTexFBO copy */
    void runa_dbg_log(const char *msg);
    /* ext<<1 | usable, for the compat-log PLATFORM line (binding-mri.cpp) */
    int runa_blt_fetch_state(void)
    {
        int ext = gl.framebuffer_fetch ? 1 : 0;
        int usable = (ext && runa_blt_fetch && !runa_blt_fetch_failed) ? 1 : 0;
        return (ext << 1) | usable;
    }
}

static bool runaBltFetchUsable()
{
    if (!runa_blt_fetch || runa_blt_fetch_failed || !gl.framebuffer_fetch)
        return false;
    BltFetchShader &s = shState->shaders().bltFetch;
    if (s.ready())
        return true;
    try
    {
        s.initFetch();
    }
    catch (const Exception &e)
    {
        runa_blt_fetch_failed = 1;
        Debug() << "RUNA patch #74: BltFetchShader unavailable, using copy path:" << e.msg;
        runa_dbg_log("RUNA patch #74: BltFetchShader compile failed; copy path for this session");
        return false;
    }
    return s.ready();
}

#define GUARD_MEGA \
{ \
if (p->megaSurface) \
throw Exception(Exception::MKXPError, \
"Operation not supported for mega surfaces"); \
}

#define GUARD_ANIMATED \
{ \
if (p->animation.enabled) \
throw Exception(Exception::MKXPError, \
"Operation not supported for animated bitmaps"); \
}

#define GUARD_UNANIMATED \
{ \
if (!p->animation.enabled) \
throw Exception(Exception::MKXPError, \
"Operation not supported for static bitmaps"); \
}

#define OUTLINE_SIZE 1

#ifndef INT16_MAX
#define INT16_MAX 32767
#endif

/* Normalize (= ensure width and
 * height are positive) */
static IntRect normalizedRect(const IntRect &rect)
{
    IntRect norm = rect;
    
    if (norm.w < 0)
    {
        norm.w = -norm.w;
        norm.x -= norm.w;
    }
    
    if (norm.h < 0)
    {
        norm.h = -norm.h;
        norm.y -= norm.h;
    }
    
    return norm;
}


// libnsgif loading callbacks, taken pretty much straight from their tests

static void *gif_bitmap_create(int width, int height)
{
    /* ensure a stupidly large bitmap is not created */
    return calloc(width * height, 4);
}


static void gif_bitmap_set_opaque(void *bitmap, bool opaque)
{
    (void) opaque;  /* unused */
    (void) bitmap;  /* unused */
    assert(bitmap);
}


static bool gif_bitmap_test_opaque(void *bitmap)
{
    (void) bitmap;  /* unused */
    assert(bitmap);
    return false;
}


static unsigned char *gif_bitmap_get_buffer(void *bitmap)
{
    assert(bitmap);
    return (unsigned char *)bitmap;
}


static void gif_bitmap_destroy(void *bitmap)
{
    assert(bitmap);
    free(bitmap);
}


static void gif_bitmap_modified(void *bitmap)
{
    (void) bitmap;  /* unused */
    assert(bitmap);
    return;
}

// --------------------

struct BitmapPrivate
{
    Bitmap *self;
    
    struct {
        int width;
        int height;
        
        bool enabled;
        bool playing;
        bool needsReset;
        bool loop;
        std::vector<TEXFBO> frames;
        float fps;
        int lastFrame;
        double startTime, playTime;
        
        inline unsigned int currentFrameIRaw() {
            if (fps <= 0) return lastFrame;
            return floor(lastFrame + (playTime / (1 / fps)));
        }
        
        unsigned int currentFrameI() {
            if (!playing || needsReset) return lastFrame;
            int i = currentFrameIRaw();
            return (loop) ? fmod(i, frames.size()) : (i > (int)frames.size() - 1) ? (int)frames.size() - 1 : i;
        }
        
        inline TEXFBO &currentFrame() {
            int i = currentFrameI();
            return frames[i];
        }
        
        inline void play() {
            playing = true;
            needsReset = true;
        }
        
        inline void stop() {
            lastFrame = currentFrameI();
            playing = false;
        }
        
        inline void seek(int frame) {
            lastFrame = clamp(frame, 0, (int)frames.size());
        }
        
        void updateTimer() {
            if (needsReset) {
                lastFrame = currentFrameI();
                playTime = 0;
                startTime = shState->runTime();
                needsReset = false;
                return;
            }
            
            playTime = shState->runTime() - startTime;
            return;
        }
    } animation;
    
    sigslot::connection prepareCon;
    
    TEXFBO gl;
    
    Font *font;
    
    /* "Mega surfaces" are a hack to allow Tilesets to be used
     * whose Bitmaps don't fit into a regular texture. They're
     * kept in RAM and will throw an error if they're used in
     * any context other than as Tilesets */
    SDL_Surface *megaSurface;
    
    /* A cached version of the bitmap in client memory, for
     * getPixel calls. Is invalidated any time the bitmap
     * is modified */
    SDL_Surface *surface;
    SDL_PixelFormat *format;
    
    /* The 'tainted' area describes which parts of the
     * bitmap are not cleared, ie. don't have 0 opacity.
     * If we're blitting / drawing text to a cleared part
     * with full opacity, we can disregard any old contents
     * in the texture and blit to it directly, saving
     * ourselves the expensive blending calculation. */
     
    /* pixman_region16_t supports bitmaps whose largest
     * dimension is no more than 32767 pixels.
     * Be certain to set pixmanUseRegion32 in the
     * constructor for larger bitmaps. */
    pixman_region16_t tainted;
    pixman_region32_t tainted32;
    bool pixmanUseRegion32;

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- tracks which
     * sub-rect of `surface` (the CPU-side pixel cache used by
     * getPixel/getRaw) has gone stale since it was last synced from
     * the GPU. Rect-scoped mutating ops (stretchBlt/fillRect/
     * gradientFillRect/clearRect) union their rect in here instead of
     * discarding the whole cache outright; createSurface() resyncs
     * just this rect on next access instead of paying a full-bitmap
     * glReadPixels for a single queried pixel. Whole-bitmap ops with
     * no natural rect (blur/hueChange/clear/etc) are unaffected -- they
     * still free `surface` outright via onModified(true), which is
     * strictly cheaper to reason about than tracking "fully dirty" as
     * a separate flag. */
    bool surfaceHasDirtyRect;
    IntRect surfaceDirtyRect;

    // For high-resolution texture replacement.
    Bitmap *selfHires;
    Bitmap *selfLores;
    bool assumingRubyGC;

    BitmapPrivate(Bitmap *self)
    : self(self),
    megaSurface(0),
    selfHires(0),
    selfLores(0),
    surface(0),
    surfaceHasDirtyRect(false),
    assumingRubyGC(false),
    pixmanUseRegion32(false)
    {
        format = SDL_AllocFormat(SDL_PIXELFORMAT_ABGR8888);
        
        animation.width = 0;
        animation.height = 0;
        animation.enabled = false;
        animation.playing = false;
        animation.loop = true;
        animation.playTime = 0;
        animation.startTime = 0;
        animation.fps = 0;
        animation.lastFrame = 0;
        
        prepareCon = shState->prepareDraw.connect(&BitmapPrivate::prepare, this);
        
        font = &shState->defaultFont();
        pixman_region_init(&tainted);
    }
    
    ~BitmapPrivate()
    {
        prepareCon.disconnect();
        SDL_FreeFormat(format);
        if (pixmanUseRegion32)
            pixman_region32_fini(&tainted32);
        else
            pixman_region_fini(&tainted);
    }
    
    TEXFBO &getGLTypes() {
        return (animation.enabled) ? animation.currentFrame() : gl;
    }
    
    void prepare()
    {
        if (!animation.enabled || !animation.playing) return;
        
        animation.updateTimer();
    }
    
    void allocSurface()
    {
        surface = SDL_CreateRGBSurface(0, getGLTypes().width, getGLTypes().height, format->BitsPerPixel,
                                       format->Rmask, format->Gmask,
                                       format->Bmask, format->Amask);
    }
    
    void clearTaintedArea()
    {
        if( pixmanUseRegion32)
        {
            pixman_region32_fini(&tainted32);
            pixman_region32_init(&tainted32);
        }
        else
        {
            pixman_region_fini(&tainted);
            pixman_region_init(&tainted);
        }
    }
    
    void addTaintedArea(const IntRect &rect)
    {
        IntRect norm = normalizedRect(rect);
        if (pixmanUseRegion32)
        {
            pixman_region32_union_rect
            (&tainted32, &tainted32, norm.x, norm.y, norm.w, norm.h);
        }
        else
        {
            pixman_region_union_rect
            (&tainted, &tainted, norm.x, norm.y, norm.w, norm.h);
        }
    }
    
    /* mkxp-z patch #70 (RUNA-523): the pixman arguments were reversed.
     *
     * pixman's contract is reg_d = reg_m - reg_s, so passing
     * (&tainted, &m_reg, &tainted) computes `rect - tainted' -- and since a
     * cleared rect normally lies wholly INSIDE the tainted region, the result
     * is empty and one transparent fill_rect wipes the bitmap's entire taint
     * record. Every later blt then sees an untainted destination and takes the
     * "fast blit" path, which is a raw copy with blending disabled (both the
     * glBlitFramebuffer and the shader route), so a source pixel with alpha 0
     * REPLACES an opaque destination pixel instead of leaving it alone.
     *
     * That is a 1px transparent gap wherever a game clears a tile and then
     * draws an overlay tile whose own bottom row is transparent over an opaque
     * base -- i.e. Essentials' refreshLayer0 on any map with animated
     * autotiles. Written with an explicit temporary rather than relying on
     * pixman's aliasing behaviour when reg_d == reg_m.
     */
    void substractTaintedArea(const IntRect &rect)
    {
        if (!touchesTaintedArea(rect))
            return;
        
        if (pixmanUseRegion32)
        {
            pixman_region32_t m_reg, res;
            pixman_region32_init_rect(&m_reg, rect.x, rect.y, rect.w, rect.h);
            pixman_region32_init(&res);
            
            pixman_region32_subtract(&res, &tainted32, &m_reg);
            pixman_region32_copy(&tainted32, &res);
            
            pixman_region32_fini(&res);
            pixman_region32_fini(&m_reg);
        }
        else
        {
            pixman_region16_t m_reg, res;
            pixman_region_init_rect(&m_reg, rect.x, rect.y, rect.w, rect.h);
            pixman_region_init(&res);
            
            pixman_region_subtract(&res, &tainted, &m_reg);
            pixman_region_copy(&tainted, &res);
            
            pixman_region_fini(&res);
            pixman_region_fini(&m_reg);
        }
    }
    
    bool touchesTaintedArea(const IntRect &rect)
    {
        pixman_region_overlap_t result;
        if (pixmanUseRegion32)
        {
            pixman_box32_t box;
            box.x1 = rect.x;
            box.y1 = rect.y;
            box.x2 = rect.x + rect.w;
            box.y2 = rect.y + rect.h;
            
            result = pixman_region32_contains_rectangle(&tainted32, &box);
        }
        else
        {
            pixman_box16_t box;
            box.x1 = rect.x;
            box.y1 = rect.y;
            box.x2 = rect.x + rect.w;
            box.y2 = rect.y + rect.h;
            
            result = pixman_region_contains_rectangle(&tainted, &box);
        }
        
        return result != PIXMAN_REGION_OUT;
    }
    
    void bindTexture(ShaderBase &shader, bool substituteLoresSize = true)
    {
        if (selfHires) {
            selfHires->bindTex(shader, substituteLoresSize);
            return;
        }

        if (animation.enabled) {
            if (selfLores) {
                Debug() << "BUG: High-res BitmapPrivate bindTexture for animations not implemented";
            }

            TEXFBO cframe = animation.currentFrame();
            TEX::bind(cframe.tex);
            shader.setTexSize(Vec2i(cframe.width, cframe.height));
            return;
        }
        TEX::bind(gl.tex);
        if (selfLores && substituteLoresSize) {
            shader.setTexSize(Vec2i(selfLores->width(), selfLores->height()));
        }
        else {
            shader.setTexSize(Vec2i(gl.width, gl.height));
        }
    }
    
    void bindFBO()
    {
        FBO::bind((animation.enabled) ? animation.currentFrame().fbo : gl.fbo);
    }
    
    void pushSetViewport(ShaderBase &shader) const
    {
        glState.viewport.pushSet(IntRect(0, 0, gl.width, gl.height));
        shader.applyViewportProj();
    }
    
    void popViewport() const
    {
        glState.viewport.pop();
    }
    
    void blitQuad(Quad &quad)
    {
        glState.blend.pushSet(false);
        quad.draw();
        glState.blend.pop();
    }
    
    void fillRect(const IntRect &rect,
                  const Vec4 &color)
    {
        if (megaSurface)
        {
            uint8_t r, g, b, a;
            r = clamp<float>(color.x, 0, 1) * 255.0f;
            g = clamp<float>(color.y, 0, 1) * 255.0f;
            b = clamp<float>(color.z, 0, 1) * 255.0f;
            a = clamp<float>(color.w, 0, 1) * 255.0f;
            SDL_FillRect(megaSurface, &rect, SDL_MapRGBA(format, r, g, b, a));
        }
        else
        {
            bindFBO();
            
            glState.scissorTest.pushSet(true);
            glState.scissorBox.pushSet(normalizedRect(rect));
            glState.clearColor.pushSet(color);
            
            FBO::clear();
            
            glState.clearColor.pop();
            glState.scissorBox.pop();
            glState.scissorTest.pop();
        }
    }
    
    static void ensureFormat(SDL_Surface *&surf, Uint32 format)
    {
        if (surf->format->format == format)
            return;
        
        SDL_Surface *surfConv = SDL_ConvertSurfaceFormat(surf, format, 0);
        SDL_FreeSurface(surf);
        surf = surfConv;
    }
    
    /* Runa patch #84 (RUNA-750, 2026-11-21): the hires companion is made on
     * DEMAND, the first time this bitmap gets text (drawText) or a blt from a
     * bitmap that has one. Upstream made it in Bitmap(w, h) for EVERY bitmap,
     * and its blt/fill_rect/draw_text write only that companion, so the lores
     * texture of a bitmap filled by blt stayed blank while Tilemap still read
     * it (tileset->getGLTypes(), tilemap.cpp "BUG: High-res Tilemap ... not
     * implemented"). Runa turns hires on for TEXT ("High-definition text",
     * RUNA-645), and with it every Essentials tileset taller than 4096 drew
     * wrong tiles, because TilesetWrapper.wrapTileset builds the wrapped sheet
     * with Bitmap.new + blt (seen in one game). A bitmap that never
     * gets text now never gets a companion, so it behaves exactly as with the
     * option off. The companion starts as an upscaled copy of what the lores
     * side holds at that moment (window skin, background), the same copy the
     * eager companion would have received blt by blt. */
    void ensureHires()
    {
        if (selfHires || selfLores || megaSurface || animation.enabled)
            return;
        if (!shState->config().enableHires)
            return;
        double f = shState->config().textureScalingFactor;
        int w = self->width(), h = self->height();
        int hw = (int)lround(f * w), hh = (int)lround(f * h);
        if (hw <= 0 || hh <= 0 || hw > glState.caps.maxTexSize || hh > glState.caps.maxTexSize)
            return; /* no mega companions: the text stays lores, as before for these */
        Bitmap *hires = new Bitmap(hw, hh, true);
        hires->setLores(self);
        /* Its own Font, as the Ruby binding gives an eager companion
         * (bitmap-binding.cpp setInitFont(hiresFont)): setInitFont after
         * setLores sets hiresMult = hw / w, and drawText's setFont copies the
         * game's font into it without touching that multiplier. Without it
         * the companion's font is the SHARED default font: text came out at
         * 1x and every drawText overwrote the default font. Owned here and
         * deleted in releaseResources with the companion. */
        ownedHiresFont = new Font();
        hires->setInitFont(ownedHiresFont);
        hires->stretchBlt(IntRect(0, 0, hw, hh), *self, IntRect(0, 0, w, h), 255);
        selfHires = hires;
        gl.selfHires = &hires->getGLTypes();
    }

    Font *ownedHiresFont = nullptr; /* Runa patch #84, see ensureHires */

    void onModified(bool freeSurface = true)
    {
        if (surface && freeSurface)
        {
            SDL_FreeSurface(surface);
            surface = 0;
        }

        if (freeSurface)
            surfaceHasDirtyRect = false;

        self->modified();
    }

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- rect-scoped ops
     * call this instead of onModified(true): keeps `surface` (the
     * cached CPU-side pixel copy) alive and just unions the affected
     * rect into surfaceDirtyRect, instead of discarding the whole
     * cache on every mutation no matter how small. Bitmap::
     * createSurface() below resyncs just that rect on next access. */
    void onModified(const IntRect &dirtyRect)
    {
        if (surface && !surfaceHasDirtyRect)
        {
            surfaceDirtyRect = normalizedRect(dirtyRect);
            surfaceHasDirtyRect = true;
        }
        else if (surface)
        {
            IntRect norm = normalizedRect(dirtyRect);
            int x1 = std::min(surfaceDirtyRect.x, norm.x);
            int y1 = std::min(surfaceDirtyRect.y, norm.y);
            int x2 = std::max(surfaceDirtyRect.x + surfaceDirtyRect.w, norm.x + norm.w);
            int y2 = std::max(surfaceDirtyRect.y + surfaceDirtyRect.h, norm.y + norm.h);
            surfaceDirtyRect = IntRect(x1, y1, x2 - x1, y2 - y1);
        }

        self->modified();
    }
};

struct BitmapOpenHandler : FileSystem::OpenHandler
{
    // Non-GIF
    SDL_Surface *surface;
    
    // GIF
    std::string error;
    gif_animation *gif;
    unsigned char *gif_data;
    size_t gif_data_size;
    
    
    BitmapOpenHandler()
    : surface(0), gif(0), gif_data(0), gif_data_size(0)
    {}
    
    bool tryRead(SDL_RWops &ops, const char *ext)
    {
        if (IMG_isGIF(&ops)) {
            // Use libnsgif to initialise the gif data
            gif = new gif_animation;
            
            gif_bitmap_callback_vt gif_bitmap_callbacks = {
                gif_bitmap_create,
                gif_bitmap_destroy,
                gif_bitmap_get_buffer,
                gif_bitmap_set_opaque,
                gif_bitmap_test_opaque,
                gif_bitmap_modified
            };
            
            gif_create(gif, &gif_bitmap_callbacks);
            
            gif_data_size = ops.size(&ops);
            
            gif_data = new unsigned char[gif_data_size];
            ops.seek(&ops, 0, RW_SEEK_SET);
            ops.read(&ops, gif_data, gif_data_size, 1);
            
            int status;
            do {
                status = gif_initialise(gif, gif_data_size, gif_data);
                if (status != GIF_OK && status != GIF_WORKING) {
                    gif_finalise(gif);
                    delete gif;
                    delete gif_data;
                    error = "Failed to initialize GIF (Error " + std::to_string(status) + ")";
                    return false;
                }
            } while (status != GIF_OK);
            
            // Decode the first frame
            status = gif_decode_frame(gif, 0);
            if (status != GIF_OK && status != GIF_WORKING) {
                error = "Failed to decode first GIF frame. (Error " + std::to_string(status) + ")";
                gif_finalise(gif);
                delete gif;
                delete gif_data;
                return false;
            }
        } else {
            surface = IMG_LoadTyped_RW(&ops, 1, ext);
        }
        return (surface || gif);
    }
};

Bitmap::Bitmap(const char *filename)
{
    std::string hiresPrefix = "Hires/";
    std::string filenameStd = filename;
    Bitmap *hiresBitmap = nullptr;
    // TODO: once C++20 is required, switch to filenameStd.starts_with(hiresPrefix)
    if (shState->config().enableHires && filenameStd.compare(0, hiresPrefix.size(), hiresPrefix) != 0) {
        // Look for a high-res version of the file.
        std::string hiresFilename = hiresPrefix + filenameStd;
        try {
            hiresBitmap = new Bitmap(hiresFilename.c_str());
            hiresBitmap->setLores(this);
        }
        catch (const Exception &e)
        {
            Debug() << "No high-res Bitmap found at" << hiresFilename;
            hiresBitmap = nullptr;
        }
    }

    BitmapOpenHandler handler;
    try {
        shState->fileSystem().openRead(handler, filename);
        
        if (!handler.error.empty()) {
            // Not loaded with SDL, but I want it to be caught with the same exception type
            throw Exception(Exception::SDLError, "Error loading image '%s': %s", filename, handler.error.c_str());
        }
        else if (!handler.gif && !handler.surface) {
            throw Exception(Exception::SDLError, "Error loading image '%s': %s",
                            filename, SDL_GetError());
        }
    } catch (const Exception &e) {
        if (hiresBitmap)
            delete hiresBitmap;
        throw e;
    }
    
    if (handler.gif) {
        if (handler.gif->width >= (uint32_t)glState.caps.maxTexSize || handler.gif->height > (uint32_t)glState.caps.maxTexSize)
        {
            if (hiresBitmap)
                delete hiresBitmap;
            throw new Exception(Exception::MKXPError, "Animation too large (%ix%i, max %ix%i)",
                                handler.gif->width, handler.gif->height, glState.caps.maxTexSize, glState.caps.maxTexSize);
        }
        
        p = new BitmapPrivate(this);
        if (handler.gif->width > INT16_MAX || handler.gif->height > INT16_MAX)
        {
            p->pixmanUseRegion32 = true;
            pixman_region_fini(&p->tainted);
            pixman_region32_init(&p->tainted32);
        }

        p->selfHires = hiresBitmap;
        
        if (handler.gif->frame_count == 1) {
            TEXFBO texfbo;
            try {
                texfbo = shState->texPool().request(handler.gif->width, handler.gif->height);
            }
            catch (const Exception &e)
            {
                gif_finalise(handler.gif);
                delete handler.gif;
                delete handler.gif_data;
                
                delete p;
                if (hiresBitmap)
                    delete hiresBitmap;
                
                throw e;
            }
            
            TEX::bind(texfbo.tex);
            TEX::uploadImage(handler.gif->width, handler.gif->height, handler.gif->frame_image, GL_RGBA);
            gif_finalise(handler.gif);
            delete handler.gif;
            delete handler.gif_data;
            
            p->gl = texfbo;
            if (p->selfHires != nullptr) {
                p->gl.selfHires = &p->selfHires->getGLTypes();
            }
            p->addTaintedArea(rect());
            return;
        }
        
        p->animation.enabled = true;
        p->animation.width = handler.gif->width;
        p->animation.height = handler.gif->height;
        
        // Guess framerate based on the first frame's delay
        p->animation.fps = 1 / ((float)handler.gif->frames[handler.gif->decoded_frame].frame_delay / 100);
        if (p->animation.fps < 0) p->animation.fps = shState->graphics().getFrameRate();
        
        // Loop gif (Either it's looping or it's not, at the moment)
        p->animation.loop = handler.gif->loop_count >= 0;
        
        int fcount = handler.gif->frame_count;
        int fcount_partial = handler.gif->frame_count_partial;
        if (fcount > fcount_partial) {
            Debug() << "Non-fatal error reading" << filename << ": Only decoded" << fcount_partial << "out of" << fcount << "frames";
        }
        for (int i = 0; i < fcount_partial; i++) {
            if (i > 0) {
                int status = gif_decode_frame(handler.gif, i);
                if (status != GIF_OK && status != GIF_WORKING) {
                    releaseResources();
                    
                    gif_finalise(handler.gif);
                    delete handler.gif;
                    delete handler.gif_data;
                    
                    throw Exception(Exception::MKXPError, "Failed to decode GIF frame %i out of %i (Status %i)",
                                    i + 1, fcount_partial, status);
                }
            }
            
            TEXFBO texfbo;
            try {
                texfbo = shState->texPool().request(p->animation.width, p->animation.height);
            }
            catch (const Exception &e)
            {
                releaseResources();
                
                gif_finalise(handler.gif);
                delete handler.gif;
                delete handler.gif_data;
                
                throw e;
            }
            
            TEX::bind(texfbo.tex);
            TEX::uploadImage(p->animation.width, p->animation.height, handler.gif->frame_image, GL_RGBA);
            p->animation.frames.push_back(texfbo);
        }
        
        gif_finalise(handler.gif);
        delete handler.gif;
        delete handler.gif_data;
        p->addTaintedArea(rect());
        return;
    }

    SDL_Surface *imgSurf = handler.surface;

    initFromSurface(imgSurf, hiresBitmap, hiresBitmap && hiresBitmap->isMega());
}

Bitmap::Bitmap(int width, int height, bool isHires)
{
    if (width <= 0 || height <= 0)
        throw Exception(Exception::RGSSError, "failed to create bitmap");
    
    Bitmap *hiresBitmap = nullptr;

    /* Runa patch #84: no eager companion; BitmapPrivate::ensureHires makes it
     * when the bitmap first gets text. */
    if (false && shState->config().enableHires && !isHires) {
        // Create a high-res version as well.
        double scalingFactor = shState->config().textureScalingFactor;
        int hiresWidth = (int)lround(scalingFactor * width);
        int hiresHeight = (int)lround(scalingFactor * height);
        hiresBitmap = new Bitmap(hiresWidth, hiresHeight, true);
        hiresBitmap->setLores(this);
    }

    if (width > glState.caps.maxTexSize || height > glState.caps.maxTexSize || (hiresBitmap && hiresBitmap->isMega()))
    {
        p = new BitmapPrivate(this);
        SDL_Surface *surface = SDL_CreateRGBSurface(0, width, height, p->format->BitsPerPixel,
                                                    p->format->Rmask,
                                                    p->format->Gmask,
                                                    p->format->Bmask,
                                                    p->format->Amask);
        if (!surface)
            throw Exception(Exception::SDLError, "Error creating Bitmap: %s",
                            SDL_GetError());
        p->megaSurface = surface;
        SDL_SetSurfaceBlendMode(p->megaSurface, SDL_BLENDMODE_NONE);
    }
    else
    {
        TEXFBO tex;
        try {
            tex = shState->texPool().request(width, height);
        } catch (const Exception &e) {
            if (hiresBitmap)
                delete hiresBitmap;
            throw e;
        }
        
        p = new BitmapPrivate(this);
        p->gl = tex;
        p->selfHires = hiresBitmap;
        if (p->selfHires != nullptr) {
            p->gl.selfHires = &p->selfHires->getGLTypes();
        }
    }
    
    if (width > INT16_MAX || height > INT16_MAX)
    {
        p->pixmanUseRegion32 = true;
        pixman_region_fini(&p->tainted);
        pixman_region32_init(&p->tainted32);
    }
    clear();
}

Bitmap::Bitmap(void *pixeldata, int width, int height)
{
    SDL_Surface *surface = SDL_CreateRGBSurface(0, width, height, p->format->BitsPerPixel,
                                                p->format->Rmask,
                                                p->format->Gmask,
                                                p->format->Bmask,
                                                p->format->Amask);
    
    if (!surface)
        throw Exception(Exception::SDLError, "Error creating Bitmap: %s",
                        SDL_GetError());
    
    memcpy(surface->pixels, pixeldata, width*height*(p->format->BitsPerPixel/8));
    
    if (surface->w > glState.caps.maxTexSize || surface->h > glState.caps.maxTexSize)
    {
        p = new BitmapPrivate(this);
        p->megaSurface = surface;
        SDL_SetSurfaceBlendMode(p->megaSurface, SDL_BLENDMODE_NONE);
    }
    else
    {
        TEXFBO tex;
        
        try
        {
            tex = shState->texPool().request(surface->w, surface->h);
        }
        catch (const Exception &e)
        {
            SDL_FreeSurface(surface);
            throw e;
        }
        
        p = new BitmapPrivate(this);
        p->gl = tex;
        
        TEX::bind(p->gl.tex);
        TEX::uploadImage(p->gl.width, p->gl.height, surface->pixels, GL_RGBA);
        
        SDL_FreeSurface(surface);
    }
    
    if (width > INT16_MAX || height > INT16_MAX)
    {
        p->pixmanUseRegion32 = true;
        pixman_region_fini(&p->tainted);
        pixman_region32_init(&p->tainted32);
    }
    p->addTaintedArea(rect());
}

// frame is -2 for "any and all", -1 for "current", anything else for a specific frame
Bitmap::Bitmap(const Bitmap &other, int frame)
{
    other.guardDisposed();
    if (frame > -2) other.ensureAnimated();
    
    /* Runa patch #81 (2026-11-13): clone/dup of a bitmap that has a hires
     * companion copies the companion too. With RUNA-645 "Sharp text" on,
     * every Bitmap.new(w, h) gets a companion and blt/draw_text write ONLY
     * the companion, so the stock copy (lores side only) was blank: one
     * game's Elite Battle System sets `sprite.bitmap = bmp.clone` every
     * frame and its battlers vanished (reproduced on device). Same
     * shape as Bitmap(TEXFBO &) below: the companion is copied first and
     * linked with setLores, the lores side is copied exactly as before. An
     * animated source or a mega one keeps the stock behaviour. */
    Bitmap *hiresBitmap = nullptr;
    if (other.hasHires() && !other.isAnimated() && !other.isMega()) {
        hiresBitmap = new Bitmap(*other.p->selfHires, frame);
        hiresBitmap->setLores(this);
    }
    else if (other.hasHires()) {
        Debug() << "BUG: High-res Bitmap from animation not implemented";
    }

    p = new BitmapPrivate(this);
    p->selfHires = hiresBitmap;

    if (other.isMega())
    {
        p->megaSurface = SDL_ConvertSurfaceFormat(other.p->megaSurface, p->format->format, 0);
    }
    // TODO: Clean me up
    else if (!other.isAnimated() || frame >= -1) {
        try {
            p->gl = shState->texPool().request(other.width(), other.height());
        } catch (const Exception &e) {
            delete p;
            if (hiresBitmap)
                delete hiresBitmap;
            throw e;
        }
        
        GLMeta::blitBegin(p->gl, false, SameScale);
        // Blit just the current frame of the other animated bitmap
        if (!other.isAnimated() || frame == -1) {
            GLMeta::blitSource(other.getGLTypes(), SameScale);
        }
        else {
            auto &frames = other.getFrames();
            GLMeta::blitSource(frames[clamp(frame, 0, (int)frames.size() - 1)], SameScale);
        }
        GLMeta::blitRectangle(rect(), rect());
        GLMeta::blitEnd();

        /* patch #81: linked AFTER the lores copy, so that copy is unchanged */
        if (p->selfHires != nullptr)
            p->gl.selfHires = &p->selfHires->getGLTypes();
    }
    else {
        p->animation.enabled = true;
        p->animation.fps = other.getAnimationFPS();
        p->animation.width = other.width();
        p->animation.height = other.height();
        p->animation.lastFrame = 0;
        p->animation.playTime = 0;
        p->animation.startTime = 0;
        p->animation.loop = other.getLooping();
        
        for (TEXFBO &sourceframe : other.getFrames()) {
            TEXFBO newframe;
            try {
                newframe = shState->texPool().request(p->animation.width, p->animation.height);
            } catch(const Exception &e) {
                releaseResources();
                throw e;
            }
            
            GLMeta::blitBegin(newframe, false, SameScale);
            GLMeta::blitSource(sourceframe, SameScale);
            GLMeta::blitRectangle(rect(), rect());
            GLMeta::blitEnd();
            
            p->animation.frames.push_back(newframe);
        }
    }
    
    if (width() > INT16_MAX || height() > INT16_MAX)
    {
        p->pixmanUseRegion32 = true;
        pixman_region_fini(&p->tainted);
        pixman_region32_init(&p->tainted32);
        pixman_region32_copy(&p->tainted32, &other.p->tainted32);
    }
    else
    {
        pixman_region_copy(&p->tainted, &other.p->tainted);
    }
}

Bitmap::Bitmap(TEXFBO &other)
{
    Bitmap *hiresBitmap = nullptr;

    if (other.selfHires != nullptr) {
        // Create a high-res version as well.
        hiresBitmap = new Bitmap(*other.selfHires);
        hiresBitmap->setLores(this);
    }

    p = new BitmapPrivate(this);
    p->selfHires = hiresBitmap;

    try {
        p->gl = shState->texPool().request(other.width, other.height);
    } catch (const Exception &e) {
        delete p;
        throw e;
    }

    if (p->selfHires != nullptr) {
        p->gl.selfHires = &p->selfHires->getGLTypes();
    }

    // Skip blitting to lores texture, since only the hires one will be displayed.
    if (p->selfHires == nullptr) {
        GLMeta::blitBegin(p->gl, false, SameScale);
        GLMeta::blitSource(other, SameScale);
        GLMeta::blitRectangle(rect(), rect());
        GLMeta::blitEnd();
    }

    if (width() > INT16_MAX || height() > INT16_MAX)
    {
        p->pixmanUseRegion32 = true;
        pixman_region_fini(&p->tainted);
        pixman_region32_init(&p->tainted32);
    }
    p->addTaintedArea(rect());
}

Bitmap::Bitmap(SDL_Surface *imgSurf, SDL_Surface *imgSurfHires, bool forceMega)
{
    Bitmap *hiresBitmap = nullptr;

    if (imgSurfHires != nullptr) {
        // Create a high-res version as well.
        hiresBitmap = new Bitmap(imgSurfHires, nullptr);
        hiresBitmap->setLores(this);
    }

    initFromSurface(imgSurf, hiresBitmap, forceMega);
}

Bitmap::~Bitmap()
{
    dispose();

    loresDispCon.disconnect();
}

void Bitmap::initFromSurface(SDL_Surface *imgSurf, Bitmap *hiresBitmap, bool forceMega)
{
    p->ensureFormat(imgSurf, SDL_PIXELFORMAT_ABGR8888);
    
    if (imgSurf->w > glState.caps.maxTexSize || imgSurf->h > glState.caps.maxTexSize || forceMega)
    {
        /* Mega surface */

        p = new BitmapPrivate(this);
        p->selfHires = hiresBitmap;
        p->megaSurface = imgSurf;
        SDL_SetSurfaceBlendMode(p->megaSurface, SDL_BLENDMODE_NONE);
    }
    else
    {
        /* Regular surface */
        TEXFBO tex;
        
        try
        {
            tex = shState->texPool().request(imgSurf->w, imgSurf->h);
        }
        catch (const Exception &e)
        {
            if (hiresBitmap)
                delete hiresBitmap;
            SDL_FreeSurface(imgSurf);
            throw e;
        }
        
        p = new BitmapPrivate(this);
        p->selfHires = hiresBitmap;
        p->gl = tex;
        if (p->selfHires != nullptr) {
            p->gl.selfHires = &p->selfHires->getGLTypes();
        }
        
        TEX::bind(p->gl.tex);
        TEX::uploadImage(p->gl.width, p->gl.height, imgSurf->pixels, GL_RGBA);
        
        SDL_FreeSurface(imgSurf);
    }
    
    if (width() > INT16_MAX || height() > INT16_MAX)
    {
        p->pixmanUseRegion32 = true;
        pixman_region_fini(&p->tainted);
        pixman_region32_init(&p->tainted32);
    }
    p->addTaintedArea(rect());
}

int Bitmap::width() const
{
    guardDisposed();
    
    if (p->megaSurface) {
        return p->megaSurface->w;
    }
    
    if (p->animation.enabled) {
        return p->animation.width;
    }
    
    return p->gl.width;
}

int Bitmap::height() const
{
    guardDisposed();
    
    if (p->megaSurface)
        return p->megaSurface->h;
    
    if (p->animation.enabled)
        return p->animation.height;
    
    return p->gl.height;
}

bool Bitmap::hasHires() const{
    guardDisposed();

    return p->selfHires;
}

DEF_ATTR_RD_SIMPLE(Bitmap, Hires, Bitmap*, p->selfHires)

void Bitmap::setHires(Bitmap *hires) {
    guardDisposed();

    hires->setLores(this);
    p->selfHires = hires;
}

void Bitmap::setLores(Bitmap *lores) {
    guardDisposed();

    p->selfLores = lores;
    loresDispCon = lores->wasDisposed.connect(&Bitmap::loresDisposal, this);

    if (p->font && p->font != &shState->defaultFont())
        p->font->setHiresMult((float)width() / (float)lores->width());
}

bool Bitmap::isMega() const{
    guardDisposed();
    
    return p->megaSurface;
}

bool Bitmap::isAnimated() const {
    guardDisposed();
    
    return p->animation.enabled;
}

IntRect Bitmap::rect() const
{
    guardDisposed();
    
    return IntRect(0, 0, width(), height());
}

void Bitmap::blt(int x, int y,
                 const Bitmap &source, const IntRect &rect,
                 int opacity)
{
    if (source.isDisposed())
        return;
    
    stretchBlt(IntRect(x, y, abs(rect.w), abs(rect.h)),
               source, rect, opacity);
}

static bool shrinkRects(float &sourcePos, float &sourceLen, const int &sBitmapLen,
                         float &destPos, float &destLen, const int &dBitmapLen, bool normalize = false)
{
    float sStart = sourceLen > 0 ? sourcePos : sourceLen + sourcePos;
    float sEnd = sourceLen > 0 ? sourceLen + sourcePos : sourcePos;
    float sLength = sEnd - sStart;
    
    if (sStart >= 0 && sEnd < sBitmapLen)
        return false;
    
    if (sStart >= sBitmapLen || sEnd < 0)
        return true;
    
    float dStart = destLen > 0 ? destPos: destLen + destPos;
    float dEnd = destLen > 0 ? destLen + destPos : destPos;
    float dLength = dEnd - dStart;
    
    float delta = sEnd - sBitmapLen;
    float dDelta;
    if (delta > 0)
    {
        dDelta = (delta / sLength) * dLength;
        sLength -= delta;
        sEnd = sBitmapLen;
        dEnd -= dDelta;
        dLength -= dDelta;
    }
    if (sStart < 0)
    {
        dDelta = (sStart / sLength) * dLength;
        sLength += sStart;
        sStart = 0;
        dStart -= dDelta;
        dLength += dDelta;
    }
    
    if (!normalize)
    {
        sourcePos = sourceLen > 0 ? sStart : sEnd;
        sourceLen = sourceLen > 0 ? sLength : -sLength;
        destPos = destLen > 0  ? dStart : dEnd;
        destLen = destLen > 0 ? dLength : -dLength;
    }
    else
    {
        // Ensure the source rect has positive dimensions, for blitting from mega surfaces
        destPos = (destLen > 0 == sourceLen > 0) ? dStart : dEnd;
        destLen = (destLen > 0 == sourceLen > 0) ? dLength : -dLength;
        sourcePos = sStart;
        sourceLen = sLength;
    }
    
    return false;
}

static bool shrinkRects(int &sourcePos, int &sourceLen, const int &sBitmapLen,
                         int &destPos, int &destLen, const int &dBitmapLen)
{
    float fSourcePos = sourcePos;
    float fSourceLen = sourceLen;
    float fDestPos = destPos;
    float fDestLen = destLen;
    
    bool ret = shrinkRects(fSourcePos, fSourceLen, sBitmapLen, fDestPos, fDestLen, dBitmapLen, true);
    
    if (!ret)
        ret = shrinkRects(fDestPos, fDestLen, dBitmapLen, fSourcePos, fSourceLen, sBitmapLen);
    
    sourcePos = round(fSourcePos);
    sourceLen = round(fSourceLen);
    destPos = round(fDestPos);
    destLen = round(fDestLen);
    
    return ret || sourceLen == 0 || destLen == 0;
}

static float bltNormOpacity(enum Bitmap::BitmapBltMode mode, int opacity)
{
    opacity = clamp(opacity, 0, 255);

    switch (mode)
    {
        case Bitmap::NORMAL:
            return (float)opacity / 255.0f;

        case Bitmap::KGL_SUBTRACT:
            return opacity >= 255 ? 1.0f : (float)opacity / 256.0f;
    }
}

static void bltFilter(enum Bitmap::BitmapBltMode mode, uint32_t &dst_pixel, uint32_t src_pixel, float norm_opacity)
{
    switch (mode)
    {
        case Bitmap::NORMAL:
            __builtin_unreachable();
            break;

        case Bitmap::KGL_SUBTRACT:
            for (size_t i = 0; i < 3; ++i)
            {
                uint8_t &old_component = ((uint8_t *)&dst_pixel)[i];
                uint8_t old_component_with_opacity = (uint8_t)std::round(norm_opacity * (float)old_component);
                uint8_t new_component = ((uint8_t *)&src_pixel)[i];
                old_component = new_component > old_component_with_opacity ? new_component - old_component_with_opacity : 0;
            }
            ((uint8_t *)&dst_pixel)[3] = 255;
            break;
    }
}

static uint32_t &getPixelAt(SDL_Surface *surf, SDL_PixelFormat *form, int x, int y)
{
    size_t offset = x*form->BytesPerPixel + y*surf->pitch;
    uint8_t *bytes = (uint8_t*) surf->pixels + offset;
    
    return *((uint32_t*) bytes);
}

void Bitmap::stretchBlt(IntRect destRect,
                        const Bitmap &source, IntRect sourceRect,
                        int opacity, bool smooth,
                        enum BitmapBltMode mode)
{
    guardDisposed();

    if (source.isDisposed())
        return;

    /* Runa patch #84: text composed in one bitmap and blt into another keeps
     * its sharpness, as it did when every bitmap had a companion. */
    if (source.hasHires())
        p->ensureHires();

    if (hasHires()) {
        int destX, destY, destWidth, destHeight;
        destX = destRect.x * p->selfHires->width() / width();
        destY = destRect.y * p->selfHires->height() / height();
        destWidth = destRect.w * p->selfHires->width() / width();
        destHeight = destRect.h * p->selfHires->height() / height();

        p->selfHires->stretchBlt(IntRect(destX, destY, destWidth, destHeight), source, sourceRect, opacity);
        return;
    }

    if (source.hasHires()) {
        int sourceX, sourceY, sourceWidth, sourceHeight;
        sourceX = sourceRect.x * source.getHires()->width() / source.width();
        sourceY = sourceRect.y * source.getHires()->height() / source.height();
        sourceWidth = sourceRect.w * source.getHires()->width() / source.width();
        sourceHeight = sourceRect.h * source.getHires()->height() / source.height();

        stretchBlt(destRect, *source.getHires(), IntRect(sourceX, sourceY, sourceWidth, sourceHeight), opacity);
        return;
    }

    opacity = clamp(opacity, 0, 255);
    
    if (opacity == 0)
        switch (mode) {
            case NORMAL:
                return;
            case KGL_SUBTRACT:
                break;
        }
    
    float normOpacity = bltNormOpacity(mode, opacity);
    
    if(shrinkRects(sourceRect.x, sourceRect.w, source.width(), destRect.x, destRect.w, width()))
        return;
    if(shrinkRects(sourceRect.y, sourceRect.h, source.height(), destRect.y, destRect.h, height()))
        return;
    
    SDL_Surface *srcSurf = source.megaSurface();
    SDL_Surface *blitTemp = 0;
    bool touchesTaintedArea = mode != NORMAL || opacity < 255 || p->touchesTaintedArea(destRect);
    bool unpack_subimage = srcSurf && gl.unpack_subimage;

    const bool scaleIsOne = sourceRect.w == destRect.w && sourceRect.h == destRect.h;
    if (scaleIsOne) {
        smooth = false;
    }

    if (p->megaSurface)
    {
        if (!srcSurf)
        {
            source.createSurface();
            srcSurf = source.p->surface;
        }
        
        if (destRect.w < 0 || destRect.h < 0)
        {
            // SDL can't handle negative dimensions when blitting, so we have to do it manually
            blitTemp = SDL_CreateRGBSurface(0, sourceRect.w, sourceRect.h, p->format->BitsPerPixel,
                                                        p->format->Rmask, p->format->Gmask,
                                                        p->format->Bmask, p->format->Amask);
            
            bool flipW = destRect.w < 0;
            bool flipH = destRect.y < 0;
            
            for(int dx = 0, sx = (flipW ? sourceRect.x + sourceRect.w - 1 : sourceRect.x);
                dx < sourceRect.w; dx++, (flipW ? sx-- : sx++))
            {
                for(int dy = 0, sy = (flipH ? sourceRect.y + sourceRect.h - 1 : sourceRect.y);
                    dy < sourceRect.h; dy++, (flipH ? sy-- : sy++))
                {
                    uint32_t &srcPixel = getPixelAt(srcSurf, p->format, sx, sy);
                    uint32_t &destPixel = getPixelAt(blitTemp, p->format, dx, dy);
                    destPixel = srcPixel;
                }
            }
            srcSurf = blitTemp;
            sourceRect.x = sourceRect.y = 0;
            destRect = normalizedRect(destRect);
        }
        
        if (touchesTaintedArea)
            SDL_SetSurfaceBlendMode(srcSurf, SDL_BLENDMODE_BLEND);
        else
            SDL_SetSurfaceBlendMode(srcSurf, SDL_BLENDMODE_NONE);
        
        Uint8 tempAlpha;
        SDL_GetSurfaceAlphaMod(srcSurf, &tempAlpha);
        SDL_SetSurfaceAlphaMod(srcSurf, opacity);
        
        if(scaleIsOne)
            SDL_BlitSurface(srcSurf, &sourceRect, p->megaSurface, &destRect);
        else
            SDL_BlitScaled(srcSurf, &sourceRect, p->megaSurface, &destRect);
        
        SDL_SetSurfaceBlendMode(srcSurf, SDL_BLENDMODE_NONE);
        SDL_SetSurfaceAlphaMod(srcSurf, tempAlpha);
        
        // Delete the source surface if the source is an animation
        if (source.p->animation.enabled && source.p->surface)
        {
            SDL_FreeSurface(source.p->surface);
            source.p->surface = 0;
        }
    }
    else if (!srcSurf && !touchesTaintedArea)
    {
        /* Fast blit */
        // TODO: Use bitmapSmoothScaling/bitmapSmoothScalingDown configs for this.
        GLMeta::blitBegin(getGLTypes());
        GLMeta::blitSource(source.getGLTypes());
        GLMeta::blitRectangle(sourceRect, destRect, smooth);
        GLMeta::blitEnd();
    }
    else
    {
        if (srcSurf)
        {
            SDL_Rect srcRect = sourceRect;
            bool subImageFix = shState->config().subImageFix;
            bool srcRectTooBig = srcRect.w > glState.caps.maxTexSize ||
                                 srcRect.h > glState.caps.maxTexSize;
            bool srcSurfTooBig = !unpack_subimage && (
                                     srcSurf->w > glState.caps.maxTexSize || 
                                     srcSurf->h > glState.caps.maxTexSize
                                 );
            
            /* Runa patch #85 (Shulong Astral sprite copies the foe): a scaled
             * blit from a MEGA surface used to upload the source frame into the
             * shared gpTexFBO scratch texture and blit from it. Elite Battle
             * does that for every animated battler on every frame, and two
             * wrappers share the one scratch: the player's Shulong (106x106
             * source) came out as the foe's 90x90 frame at x2 in the top-left
             * with its own old frame in the strip to the right and below,
             * exactly what a scratch that kept the foe's upload would give
             * (the same family as RUNA-526 / RUNA-667, "whatever the previous
             * tenant left"). Scale on the CPU, as RUNA-667 does for squeezed
             * text, and upload straight into this bitmap. Only the plain
             * case: NORMAL mode, opaque, untouched destination, no flip. */
            bool runaCpuScaled = false;
            if (!scaleIsOne && !touchesTaintedArea && !subImageFix && mode == NORMAL &&
                destRect.w > 0 && destRect.h > 0 && srcRect.w > 0 && srcRect.h > 0 &&
                !srcRectTooBig && !srcSurfTooBig)
            {
                blitTemp =
                    SDL_CreateRGBSurface(0, destRect.w, destRect.h, p->format->BitsPerPixel,
                                         p->format->Rmask, p->format->Gmask,
                                         p->format->Bmask, p->format->Amask);
                if (!blitTemp)
                    throw Exception(Exception::SDLError, "Error creating temporary surface for blitting: %s",
                                    SDL_GetError());

                int cpuError;
                if (smooth)
                {
                    cpuError = SDL_SoftStretchLinear(srcSurf, &srcRect, blitTemp, 0);
                }
                else
                {
                    SDL_Rect cpuTmpRect = {0, 0, blitTemp->w, blitTemp->h};
                    cpuError = SDL_LowerBlitScaled(srcSurf, &srcRect, blitTemp, &cpuTmpRect);
                }

                if (cpuError)
                {
                    SDL_FreeSurface(blitTemp);
                    blitTemp = 0;
                    throw Exception(Exception::SDLError, "Failed to blit surface: %s", SDL_GetError());
                }

                srcSurf = blitTemp;
                sourceRect.x = 0;
                sourceRect.y = 0;
                sourceRect.w = srcSurf->w;
                sourceRect.h = srcSurf->h;
                unpack_subimage = false;
                runaCpuScaled = true;
            }

            if (!runaCpuScaled && (srcRectTooBig || srcSurfTooBig))
            {
                int error;
                if (srcRectTooBig)
                {
                    /* We have to resize it here anyway, so use software resizing */
                    blitTemp =
                        SDL_CreateRGBSurface(0, abs(destRect.w), abs(destRect.h), p->format->BitsPerPixel,
                                             p->format->Rmask, p->format->Gmask,
                                             p->format->Bmask, p->format->Amask);
                    if (!blitTemp)
                        throw Exception(Exception::SDLError, "Error creating temporary surface for blitting: %s",
                                        SDL_GetError());
                    
                    if (smooth)
                    {
                        if (mode == NORMAL)
                            error = SDL_SoftStretchLinear(srcSurf, &srcRect, blitTemp, 0);
                        else
                        {

                            double w_ratio = (double)srcRect.w / (double)destRect.w;
                            double h_ratio = (double)srcRect.h / (double)destRect.h;
                            for (size_t r = 0; r < (size_t)blitTemp->h; ++r)
                                for (size_t c = 0; c < (size_t)blitTemp->w; ++c)
                                {
                                    size_t src_c0 = (size_t)std::floor(w_ratio * c);
                                    size_t src_r0 = (size_t)std::floor(h_ratio * r);
                                    double src_w0 = w_ratio * c - src_c0;
                                    double src_h0 = h_ratio * r - src_r0;
                                    double src_00 = ((uint32_t *)srcSurf->pixels)[(size_t)srcSurf->w * ((size_t)srcRect.y + src_r0) + ((size_t)srcRect.x + src_c0)];
                                    double src_01 = src_c0 + 1 >= (size_t)srcRect.w
                                        ? src_00
                                        : ((uint32_t *)srcSurf->pixels)[(size_t)srcSurf->w * ((size_t)srcRect.y + src_r0) + ((size_t)srcRect.x + src_c0 + 1)];
                                    double src_10 = src_r0 + 1 >= (size_t)srcRect.h
                                        ? src_00
                                        : ((uint32_t *)srcSurf->pixels)[(size_t)srcSurf->w * ((size_t)srcRect.y + src_r0 + 1) + ((size_t)srcRect.x + src_c0)];
                                    double src_11 = src_c0 + 1 >= (size_t)srcRect.w
                                        ? src_10
                                        : (size_t)src_r0 + 1 >= (size_t)srcRect.h
                                        ? src_01
                                        : ((uint32_t *)srcSurf->pixels)[(size_t)srcSurf->w * ((size_t)srcRect.y + src_r0 + 1) + ((size_t)srcRect.x + src_c0 + 1)];
                                    uint32_t &dst_pixel = ((uint32_t *)blitTemp->pixels)[(size_t)blitTemp->w * r + c];
                                    uint32_t src_pixel = std::round(
                                        src_00 * (1. - src_w0) * (1. - src_h0)
                                            + src_01 * (1. - src_w0) * src_h0
                                            + src_10 * src_w0 * (1. - src_h0)
                                            + src_11 * src_w0 * src_h0
                                    );
                                    bltFilter(mode, dst_pixel, src_pixel, normOpacity);
                                }
                        }
                        smooth = false;
                    }
                    else
                    {
                        if (mode == NORMAL)
                        {
                            SDL_Rect tmpRect = {0, 0, blitTemp->w, blitTemp->h};
                            error = SDL_LowerBlitScaled(srcSurf, &srcRect, blitTemp, &tmpRect);
                        }
                        else
                        {
                            double w_ratio = (double)srcRect.w / (double)destRect.w;
                            double h_ratio = (double)srcRect.h / (double)destRect.h;
                            for (size_t r = 0; r < (size_t)blitTemp->h; ++r)
                                for (size_t c = 0; c < (size_t)blitTemp->w; ++c)
                                {
                                    uint32_t &dst_pixel = ((uint32_t *)blitTemp->pixels)[(size_t)blitTemp->w * r + c];
                                    uint32_t src_pixel = ((uint32_t *)srcSurf->pixels)[(size_t)srcSurf->w * ((size_t)srcRect.y + (size_t)std::round(h_ratio * r)) + ((size_t)srcRect.x + (size_t)std::round(w_ratio * c))];
                                    bltFilter(mode, dst_pixel, src_pixel, normOpacity);
                                }
                        }
                    }
                    unpack_subimage = false;
                }
                else
                {
                    /* Just crop it, let the shader resize it later */
                    blitTemp =
                        SDL_CreateRGBSurface(0, sourceRect.w, sourceRect.h, p->format->BitsPerPixel,
                                             p->format->Rmask, p->format->Gmask,
                                             p->format->Bmask, p->format->Amask);
                    if (!blitTemp)
                        throw Exception(Exception::SDLError, "Error creating temporary surface for blitting: %s",
                                        SDL_GetError());
                    
                    SDL_Rect tmpRect = {0, 0, blitTemp->w, blitTemp->h};
                    error = SDL_LowerBlit(srcSurf, &srcRect, blitTemp, &tmpRect);
                }
                
                if (error)
                {
                    SDL_FreeSurface(blitTemp);
                    throw Exception(Exception::SDLError, "Failed to blit surface: %s", SDL_GetError());
                }
                
                srcSurf = blitTemp;
                
                sourceRect.w = srcSurf->w;
                sourceRect.h = srcSurf->h;
                sourceRect.x = 0;
                sourceRect.y = 0;
            }
            
            if (!touchesTaintedArea)
            {
                if (!subImageFix &&
                    (scaleIsOne || runaCpuScaled) &&
                    (unpack_subimage || (srcSurf->w == sourceRect.w && srcSurf->h == sourceRect.h))
                   )
                {
                    /* No scaling needed */
                    TEX::bind(getGLTypes().tex);
                    if (unpack_subimage)
                    {
                        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, srcSurf->w);
                        gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, sourceRect.x);
                        gl.PixelStorei(GL_UNPACK_SKIP_ROWS, sourceRect.y);
                    }
                    TEX::uploadSubImage(destRect.x, destRect.y,
                                        destRect.w, destRect.h,
                                        srcSurf->pixels, GL_RGBA);
                    
                    if (unpack_subimage)
                        GLMeta::subRectImageEnd();
                }
                else
                {
                    /* Resizing or subImageFix involved: need to use intermediary TexFBO */
                    TEXFBO *gpTF;
                    if (unpack_subimage)
                        gpTF = &shState->gpTexFBO(sourceRect.w, sourceRect.h);
                    else
                        gpTF = &shState->gpTexFBO(srcSurf->w, srcSurf->h);
                    TEX::bind(gpTF->tex);
                    
                    if (unpack_subimage)
                    {
                        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, srcSurf->w);
                        gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, sourceRect.x);
                        gl.PixelStorei(GL_UNPACK_SKIP_ROWS, sourceRect.y);
                        sourceRect.x = 0;
                        sourceRect.y = 0;
                        TEX::uploadSubImage(0, 0, sourceRect.w, sourceRect.h, srcSurf->pixels, GL_RGBA);
                        GLMeta::subRectImageEnd();
                    }
                    else
                    {
                        TEX::uploadSubImage(0, 0, srcSurf->w, srcSurf->h, srcSurf->pixels, GL_RGBA);
                    }
                    
                    GLMeta::blitBegin(getGLTypes());
                    GLMeta::blitSource(*gpTF);
                    GLMeta::blitRectangle(sourceRect, destRect, smooth);
                    GLMeta::blitEnd();
                }
            }
        }
        if (touchesTaintedArea)
        {
            /* We're touching a tainted area or still need to reduce opacity */
             
            /* Fragment pipeline */
            
            /* Runa patch #74: with framebuffer fetch the destination is read
             * in place, so there is no scratch copy and no target switch. */
            const bool useFetch = (mode == NORMAL) && runaBltFetchUsable();
            TEXFBO *gpTexP = 0;
            Vec2i gpTexSize;
            
            if (useFetch)
            {
                ++runa_blt_fetch_calls;
            }
            else
            {
                ++runa_blt_copy_calls;
                gpTexP = &shState->gpTexFBO(abs(destRect.w), abs(destRect.h));
                GLMeta::blitBegin(*gpTexP, false, SameScale);
                GLMeta::blitSource(getGLTypes(), SameScale);
                GLMeta::blitRectangle(destRect, IntRect(0, 0, abs(destRect.w), abs(destRect.h)));
                GLMeta::blitEnd();
            }
            
            int sourceWidth, sourceHeight;
            FloatRect bltSubRect;
            if (srcSurf)
            {
                if (unpack_subimage)
                {
                    shState->ensureTexSize(sourceRect.w, sourceRect.h, gpTexSize);
                }
                else
                {
                    shState->ensureTexSize(srcSurf->w, srcSurf->h, gpTexSize);
                }
                sourceWidth = gpTexSize.x;
                sourceHeight = gpTexSize.y;
                
                shState->bindTex();
                
                if (unpack_subimage)
                {
                    gl.PixelStorei(GL_UNPACK_ROW_LENGTH, srcSurf->w);
                    gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, sourceRect.x);
                    gl.PixelStorei(GL_UNPACK_SKIP_ROWS, sourceRect.y);
                    sourceRect.x = 0;
                    sourceRect.y = 0;
                    
                    TEX::uploadSubImage(0, 0, sourceRect.w, sourceRect.h, srcSurf->pixels, GL_RGBA);
                    GLMeta::subRectImageEnd();
                }
                else
                {
                    TEX::uploadSubImage(0, 0, srcSurf->w, srcSurf->h, srcSurf->pixels, GL_RGBA);
                }
            }
            else
            {
                sourceWidth = source.width();
                sourceHeight = source.height();
            }
            BltShader &shader = useFetch ? static_cast<BltShader &>(shState->shaders().bltFetch)
                              : (mode == KGL_SUBTRACT ? shState->shaders().kglSubtract : shState->shaders().blt);
            shader.bind();
            if (srcSurf)
            {
                shader.setTexSize(gpTexSize);
            }
            else
            {
                source.p->bindTexture(shader, false);
            }
            shader.setSource();
            if (!useFetch)
            {
                bltSubRect = FloatRect((float) sourceRect.x / sourceWidth,
                                       (float) sourceRect.y / sourceHeight,
                                       ((float) sourceWidth / sourceRect.w) * ((float) abs(destRect.w) / gpTexP->width),
                                       ((float) sourceHeight / sourceRect.h) * ((float) abs(destRect.h) / gpTexP->height));
                shader.setDestination(gpTexP->tex);
                shader.setSubRect(bltSubRect);
            }
            shader.setOpacity(normOpacity);
            
            Quad &quad = shState->gpQuad();
            quad.setTexPosRect(sourceRect, destRect);
            quad.setColor(Vec4(1, 1, 1, normOpacity));
            
            p->bindFBO();
            p->pushSetViewport(shader);
            
            if (smooth)
                TEX::setSmooth(true);
            
            p->blitQuad(quad);
            
            p->popViewport();
            
            if (smooth)
                TEX::setSmooth(false);
        }
    }
    
    if (blitTemp)
        SDL_FreeSurface(blitTemp);

    p->addTaintedArea(destRect);
    p->onModified(destRect);
}

void Bitmap::fillRect(int x, int y,
                      int width, int height,
                      const Vec4 &color)
{
    fillRect(IntRect(x, y, width, height), color);
}

void Bitmap::fillRect(const IntRect &rect, const Vec4 &color)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        int destX, destY, destWidth, destHeight;
        destX = rect.x * p->selfHires->width() / width();
        destY = rect.y * p->selfHires->height() / height();
        destWidth = rect.w * p->selfHires->width() / width();
        destHeight = rect.h * p->selfHires->height() / height();

        p->selfHires->fillRect(IntRect(destX, destY, destWidth, destHeight), color);
    }

    p->fillRect(rect, color);
    
    if (color.w == 0)
    /* Clear op */
        p->substractTaintedArea(rect);
    else
    /* Fill op */
        p->addTaintedArea(rect);

    p->onModified(rect);
}

void Bitmap::gradientFillRect(int x, int y,
                              int width, int height,
                              const Vec4 &color1, const Vec4 &color2,
                              bool vertical)
{
    gradientFillRect(IntRect(x, y, width, height), color1, color2, vertical);
}

void Bitmap::gradientFillRect(const IntRect &rect,
                              const Vec4 &color1, const Vec4 &color2,
                              bool vertical)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (rect.w <= 0 || rect.h <= 0 || rect.x >= width() || rect.y >= height() ||
        rect.w < -rect.x || rect.h < -rect.y)
        return;
    
    if (hasHires()) {
        int destX, destY, destWidth, destHeight;
        destX = rect.x * p->selfHires->width() / width();
        destY = rect.y * p->selfHires->height() / height();
        destWidth = rect.w * p->selfHires->width() / width();
        destHeight = rect.h * p->selfHires->height() / height();

        p->selfHires->gradientFillRect(IntRect(destX, destY, destWidth, destHeight), color1, color2, vertical);
    }


    if (p->megaSurface)
    {
        float progress = 0.0f;
        float invProgress = 1.0f;
        Color c1 = color1;
        Color c2 = color2;
        int orig, end;
        uint8_t r, g, b, a;
        float max;
        SDL_Rect destRect = rect;
        int *current;
        if (vertical)
        {
            destRect.w = std::min(rect.w, width() - rect.x);
            destRect.h = 1;
            
            current = &destRect.y;
            orig = rect.y;
            max = rect.h - 1;
            end = std::min(rect.y + rect.h, height());
        }
        else
        {
            destRect.w = 1;
            destRect.h = std::min(rect.h, height() - rect.y);
            
            current = &destRect.x;
            orig = rect.x;
            max = rect.w - 1;
            end = std::min(rect.x + rect.w, width());
        }
        while (*current < end)
        {
            progress = (*current - orig) / max;
            invProgress = 1.0f - progress;
            r = round((c1.red * invProgress) + (c2.red * progress));
            g = round((c1.green * invProgress) + (c2.green * progress));
            b = round((c1.blue * invProgress) + (c2.blue * progress));
            a = round((c1.alpha * invProgress) + (c2.alpha * progress));
            Uint32 color = SDL_MapRGBA(p->format, r, g, b, a);
            
            SDL_FillRect(p->megaSurface, &destRect, color);
            
            (*current)++;
        }
    }
    else
    {
        SimpleColorShader &shader = shState->shaders().simpleColor;
        shader.bind();
        shader.setTranslation(Vec2i());
        
        Quad &quad = shState->gpQuad();
        
        if (vertical)
        {
            quad.vert[0].color = color1;
            quad.vert[1].color = color1;
            quad.vert[2].color = color2;
            quad.vert[3].color = color2;
        }
        else
        {
            quad.vert[0].color = color1;
            quad.vert[3].color = color1;
            quad.vert[1].color = color2;
            quad.vert[2].color = color2;
        }
        
        quad.setPosRect(rect);
        
        p->bindFBO();
        p->pushSetViewport(shader);
        
        p->blitQuad(quad);
        
        p->popViewport();
    }
    
    p->addTaintedArea(rect);

    p->onModified(rect);
}

void Bitmap::clearRect(int x, int y, int width, int height)
{
    clearRect(IntRect(x, y, width, height));
}

void Bitmap::clearRect(const IntRect &rect)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        int destX, destY, destWidth, destHeight;
        destX = rect.x * p->selfHires->width() / width();
        destY = rect.y * p->selfHires->height() / height();
        destWidth = rect.w * p->selfHires->width() / width();
        destHeight = rect.h * p->selfHires->height() / height();

        p->selfHires->clearRect(IntRect(destX, destY, destWidth, destHeight));
    }

    p->fillRect(rect, Vec4());

    p->substractTaintedArea(rect);

    p->onModified(rect);
}

void Bitmap::blur()
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        p->selfHires->blur();
    }

    // TODO: Is there some kind of blur radius that we need to handle for high-res mode?

    if(p->megaSurface)
    {
        int buffer = 5;
        
        int widthMult = 1;
        int tmpWidth = width();
        int bufferX = 0;
        
        int heightMult = 1;
        int tmpHeight = height();
        int bufferY = 0;
        
        if(width() > glState.caps.maxTexSize)
        {
            widthMult = ceil((float) width() / (glState.caps.maxTexSize - (buffer * 2)));
            tmpWidth = ceil((float) width() / widthMult) + (buffer * 2);
            bufferX = buffer;
        }
        if(height() > glState.caps.maxTexSize)
        {
            heightMult = ceil((float) height() / (glState.caps.maxTexSize - (buffer * 2)));
            tmpHeight = ceil((float) height() / heightMult) + (buffer * 2);
            bufferY = buffer;
        }
        
        Bitmap *tmp = new Bitmap(tmpWidth + (bufferX * 2), tmpHeight + (bufferY * 2), true);
        IntRect sourceRect = tmp->rect();
        IntRect destRect = {};
        
        pixman_region16_t originalTainted;
        pixman_region32_t originalTainted32;
        if (p->pixmanUseRegion32)
        {
            pixman_region32_init(&originalTainted32);
            pixman_region32_copy(&originalTainted32, &p->tainted32);
        }
        else
        {
            pixman_region_init(&originalTainted);
            pixman_region_copy(&originalTainted, &p->tainted);
        }
        for (int i = 0; i < widthMult; i++)
        {
            int tmpX = i ? bufferX : 0;
            sourceRect.x = (tmpWidth - tmpX) * i;
            destRect.x = sourceRect.x + tmpX;
            destRect.w = sourceRect.w - (bufferX * (i ? 2 : 1));
            
            for (int j = 0; j < heightMult; j++)
            {
                int tmpY = j ? bufferY : 0;
                sourceRect.y = (tmpHeight - tmpY) * j;
                destRect.y = sourceRect.y + tmpY;
                destRect.h = sourceRect.h - (bufferY * (j ? 2 : 1));
                
                tmp->clear();
                p->clearTaintedArea();
                
                IntRect tmpRect = tmp->rect();
                tmpRect.x = tmpRect.w - std::min(sourceRect.w, width() - sourceRect.x);
                tmpRect.y = tmpRect.h - std::min(sourceRect.h, height() - sourceRect.y);
                tmpRect.w = sourceRect.w;
                tmpRect.h = sourceRect.h;
                
                
                tmp->stretchBlt(tmpRect, *this, sourceRect, 255);
                tmp->blur();
                
                stretchBlt(destRect, *tmp, IntRect(tmpRect.x + tmpX, tmpRect.y + tmpY, destRect.w, destRect.h), 255);
            }
        }
        delete tmp;
        p->clearTaintedArea();
        if (p->pixmanUseRegion32)
        {
            pixman_region32_copy(&p->tainted32, &originalTainted32);
            pixman_region32_fini(&originalTainted32);
        }
        else
        {
            pixman_region_copy(&p->tainted, &originalTainted);
            pixman_region_fini(&originalTainted);
        }
    }
    else
    {
        Quad &quad = shState->gpQuad();
        FloatRect rect(0, 0, width(), height());
        quad.setTexPosRect(rect, rect);
        
        TEXFBO auxTex = shState->texPool().request(width(), height());
        
        BlurShader &shader = shState->shaders().blur;
        BlurShader::HPass &pass1 = shader.pass1;
        BlurShader::VPass &pass2 = shader.pass2;
        
        glState.blend.pushSet(false);
        glState.viewport.pushSet(IntRect(0, 0, width(), height()));
        
        TEX::bind(p->gl.tex);
        FBO::bind(auxTex.fbo);
        
        pass1.bind();
        pass1.setTexSize(Vec2i(width(), height()));
        pass1.applyViewportProj();
        
        quad.draw();
        
        TEX::bind(auxTex.tex);
        p->bindFBO();
        
        pass2.bind();
        pass2.setTexSize(Vec2i(width(), height()));
        pass2.applyViewportProj();
        
        quad.draw();
        
        glState.viewport.pop();
        glState.blend.pop();
        
        shState->texPool().release(auxTex);
        
        p->onModified();
    }
}

void Bitmap::radialBlur(int angle, int divisions)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_ANIMATED;
    
    if (hasHires()) {
        p->selfHires->radialBlur(angle, divisions);
        return;
    }

    angle     = clamp<int>(angle, 0, 359);
    divisions = clamp<int>(divisions, 2, 100);
    
    const int _width = width();
    const int _height = height();
    
    float angleStep = (float) angle / (divisions-1);
    float opacity   = 1.0f / divisions;
    float baseAngle = -((float) angle / 2);
    
    ColorQuadArray qArray;
    qArray.resize(5);
    
    std::vector<Vertex> &vert = qArray.vertices;
    
    int i = 0;
    
    /* Center */
    FloatRect texRect(0, 0, _width, _height);
    FloatRect posRect(0, 0, _width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Upper */
    posRect = FloatRect(0, 0, _width, -_height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Lower */
    posRect = FloatRect(0, _height*2, _width, -_height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Left */
    posRect = FloatRect(0, 0, -_width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Right */
    posRect = FloatRect(_width*2, 0, -_width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    for (int i = 0; i < 4*5; ++i)
        vert[i].color = Vec4(1, 1, 1, opacity);
    
    qArray.commit();
    
    TEXFBO newTex = shState->texPool().request(_width, _height);
    
    FBO::bind(newTex.fbo);
    
    glState.clearColor.pushSet(Vec4());
    FBO::clear();
    
    Transform trans;
    trans.setOrigin(Vec2(_width / 2.0f, _height / 2.0f));
    trans.setPosition(Vec2(_width / 2.0f, _height / 2.0f));
    
    glState.blendMode.pushSet(BlendAddition);
    
    SimpleMatrixShader &shader = shState->shaders().simpleMatrix;
    shader.bind();
    
    p->bindTexture(shader, false);
    TEX::setSmooth(true);
    
    p->pushSetViewport(shader);
    
    for (int i = 0; i < divisions; ++i)
    {
        trans.setRotation(baseAngle + i*angleStep);
        shader.setMatrix(trans.getMatrix());
        qArray.draw();
    }
    
    p->popViewport();
    
    TEX::setSmooth(false);
    
    glState.blendMode.pop();
    glState.clearColor.pop();
    
    shState->texPool().release(p->gl);
    p->gl = newTex;
    
    p->onModified();
}

void Bitmap::clear()
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        p->selfHires->clear();
    }

    if (p->megaSurface)
    {
        SDL_Rect fRect = rect();
        SDL_FillRect(p->megaSurface, &fRect, 0);
    }
    else
    {
        p->bindFBO();
        
        glState.clearColor.pushSet(Vec4());
        
        FBO::clear();
        
        glState.clearColor.pop();
    }
    
    p->clearTaintedArea();
    
    p->onModified();
}

void Bitmap::createSurface() const
{
    if (p->surface && !p->surfaceHasDirtyRect)
        return;

    if (!p->surface)
    {
        p->allocSurface();

        p->bindFBO();

        glState.viewport.pushSet(IntRect(0, 0, width(), height()));

        gl.ReadPixels(0, 0, width(), height(), GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);

        glState.viewport.pop();

        p->surfaceHasDirtyRect = false;
        return;
    }

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- `surface` already
     * exists but only `surfaceDirtyRect` has gone stale since it was
     * cached (a rect-scoped op ran without discarding it outright);
     * resync just that rect instead of a full-bitmap discard+reread.
     * GLES2 has no GL_PACK_ROW_LENGTH, so a sub-rect can't be read
     * directly into the destination's own row stride -- read into a
     * tightly-packed scratch buffer instead, then copy row-by-row into
     * `surface` at the right offset. Uses the exact same (x, y) origin
     * convention as the full-bitmap read above, which this project has
     * always relied on being correct for this FBO -- safe to
     * over-fetch (rect is clamped to bitmap bounds below), never
     * under-fetch. */
    IntRect bounds(0, 0, width(), height());
    IntRect dirty;

    if (!SDL_IntersectRect(&p->surfaceDirtyRect, &bounds, &dirty) || dirty.w <= 0 || dirty.h <= 0)
    {
        p->surfaceHasDirtyRect = false;
        return;
    }

    std::vector<uint8_t> scratch((size_t)dirty.w * dirty.h * 4);

    p->bindFBO();

    glState.viewport.pushSet(IntRect(0, 0, width(), height()));

    gl.ReadPixels(dirty.x, dirty.y, dirty.w, dirty.h, GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());

    glState.viewport.pop();

    uint8_t *destBase = (uint8_t*)p->surface->pixels;
    int destPitch = p->surface->pitch;

    for (int row = 0; row < dirty.h; ++row)
    {
        uint8_t *destRow = destBase + (size_t)(dirty.y + row) * destPitch + (size_t)dirty.x * 4;
        const uint8_t *srcRow = scratch.data() + (size_t)row * dirty.w * 4;
        memcpy(destRow, srcRow, (size_t)dirty.w * 4);
    }

    p->surfaceHasDirtyRect = false;
}

Color Bitmap::getPixel(int x, int y) const
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        Debug() << "GAME BUG: Game is calling getPixel on low-res Bitmap; you may want to patch the game to improve graphics quality.";

        int xHires = x * p->selfHires->width() / width();
        int yHires = y * p->selfHires->height() / height();

        // We take the average color from the high-res Bitmap.
        // RGB channels skip fully transparent pixels when averaging.
        int w = p->selfHires->width() / width();
        int h = p->selfHires->height() / height();

        if (w >= 1 && h >= 1) {
            double rSum = 0.;
            double gSum = 0.;
            double bSum = 0.;
            double aSum = 0.;

            long long rgbCount = 0;
            long long aCount = 0;

            for (int thisX = xHires; thisX < xHires+w && thisX < p->selfHires->width(); thisX++) {
                for (int thisY = yHires; thisY < yHires+h && thisY < p->selfHires->height(); thisY++) {
                    Color thisColor = p->selfHires->getPixel(thisX, thisY);
                    if (thisColor.getAlpha() >= 1.0) {
                        rSum += thisColor.getRed();
                        gSum += thisColor.getGreen();
                        bSum += thisColor.getBlue();
                        rgbCount++;
                    }
                    aSum += thisColor.getAlpha();
                    aCount++;
                }
            }

            double rAvg = rSum / (double)rgbCount;
            double gAvg = gSum / (double)rgbCount;
            double bAvg = bSum / (double)rgbCount;
            double aAvg = aSum / (double)aCount;

            return Color(rAvg, gAvg, bAvg, aAvg);
        }
    }

    if (x < 0 || y < 0 || x >= width() || y >= height())
        return Vec4();

    SDL_Surface *surf = nullptr;
    if (p->megaSurface)
        surf = p->megaSurface;
    else
    {
        /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- must go through
         * createSurface() unconditionally, not just when `surface` is
         * null: `surface` can now be non-null but partially stale (see
         * createSurface()'s own dirty-rect resync). createSurface()
         * itself early-returns cheaply when there's nothing to resync. */
        createSurface();
        surf = p->surface;
    }

    uint32_t pixel = getPixelAt(surf, p->format, x, y);
    
    return Color((pixel >> p->format->Rshift) & 0xFF,
                 (pixel >> p->format->Gshift) & 0xFF,
                 (pixel >> p->format->Bshift) & 0xFF,
                 (pixel >> p->format->Ashift) & 0xFF);
}

void Bitmap::setPixel(int x, int y, const Color &color)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        Debug() << "GAME BUG: Game is calling setPixel on low-res Bitmap; you may want to patch the game to improve graphics quality.";

        int xHires = x * p->selfHires->width() / width();
        int yHires = y * p->selfHires->height() / height();

        int w = p->selfHires->width() / width();
        int h = p->selfHires->height() / height();

        if (w >= 1 && h >= 1) {
            for (int thisX = xHires; thisX < xHires+w && thisX < p->selfHires->width(); thisX++) {
                for (int thisY = yHires; thisY < yHires+h && thisY < p->selfHires->height(); thisY++) {
                    p->selfHires->setPixel(thisX, thisY, color);
                }
            }
        }
    }

    uint8_t pixel[] =
    {
        (uint8_t) clamp<double>(color.red,   0, 255),
        (uint8_t) clamp<double>(color.green, 0, 255),
        (uint8_t) clamp<double>(color.blue,  0, 255),
        (uint8_t) clamp<double>(color.alpha, 0, 255)
    };
    
    if (!p->megaSurface)
    {
        TEX::bind(p->gl.tex);
        TEX::uploadSubImage(x, y, 1, 1, &pixel, GL_RGBA);
    }
    
    p->addTaintedArea(IntRect(x, y, 1, 1));
    
    SDL_Surface *surf = nullptr;
    if (p->megaSurface)
        surf = p->megaSurface;
    else
    {
        /* Setting just a single pixel is no reason to throw away the
         * whole cached surface; we can just apply the same change */
        
        if (p->surface)
            surf = p->surface;
    }
    
    if (surf)
    {
        uint32_t &surfPixel = getPixelAt(surf, p->format, x, y);
        surfPixel = SDL_MapRGBA(p->format, pixel[0], pixel[1], pixel[2], pixel[3]);
    }
    
    p->onModified(false);
}

bool Bitmap::getRaw(void *output, int output_size)
{
    if (output_size != width()*height()*4) return false;
    
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "GAME BUG: Game is calling getRaw on low-res Bitmap; you may want to patch the game to improve graphics quality.";
    }

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- `surface` can now
     * be non-null but only partially stale (see createSurface()); make
     * sure it's resynced before trusting it below, same as getPixel
     * already does via its own createSurface() call. Only acts when a
     * dirty rect is actually pending, so the no-cache-yet case below is
     * unchanged (still a single direct full read into `output`). */
    if (!p->animation.enabled && p->surface && p->surfaceHasDirtyRect)
        createSurface();

    if (!p->animation.enabled && (p->surface || p->megaSurface)) {
        void *src = (p->megaSurface) ? p->megaSurface->pixels : p->surface->pixels;
        memcpy(output, src, output_size);
    }
    else {
        FBO::bind(getGLTypes().fbo);
        gl.ReadPixels(0,0,width(),height(),GL_RGBA,GL_UNSIGNED_BYTE,output);
    }
    return true;
}

void Bitmap::replaceRaw(void *pixel_data, int size)
{
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "GAME BUG: Game is calling replaceRaw on low-res Bitmap; you may want to patch the game to improve graphics quality.";
    }

    int w = width();
    int h = height();
    int requiredsize = w*h*4;
    
    if (size != w*h*4)
        throw Exception(Exception::MKXPError, "Replacement bitmap data is not large enough (given %i bytes, need %i)", size, requiredsize);
    
    if (p->megaSurface)
    {
        // This should always be true
        if (p->megaSurface->format->BitsPerPixel == 32)
            memcpy(p->megaSurface->pixels, pixel_data, w*h*4);
    }
    else
    {
        TEX::bind(getGLTypes().tex);
        TEX::uploadImage(w, h, pixel_data, GL_RGBA);
    }
    
    taintArea(IntRect(0,0,w,h));
    p->onModified();
}

void Bitmap::saveToFile(const char *filename)
{
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "GAME BUG: Game is calling saveToFile on low-res Bitmap; you may want to patch the game to improve graphics quality.";
    }

    SDL_Surface *surf;

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- resync a
     * partially-stale `surface` before reading it below, same as
     * getPixel/getRaw. */
    if (p->surface && p->surfaceHasDirtyRect)
        createSurface();

    if (p->surface || p->megaSurface) {
        surf = (p->surface) ? p->surface : p->megaSurface;
    }
    else {
        surf = SDL_CreateRGBSurface(0, width(), height(),p->format->BitsPerPixel, p->format->Rmask,p->format->Gmask,p->format->Bmask,p->format->Amask);
        
        if (!surf)
            throw Exception(Exception::SDLError, "Failed to prepare bitmap for saving: %s", SDL_GetError());
        
        getRaw(surf->pixels, surf->w * surf->h * 4);
    }
    
    // Try and determine the intended image format from the filename extension
    const char *period = strrchr(filename, '.');
    int filetype = 0;
    if (period) {
        period++;
        std::string ext;
        for (int i = 0; i < (int)strlen(period); i++) {
            ext += tolower(period[i]);
        }
        
        if (!ext.compare("png")) {
            filetype = 1;
        }
        else if (!ext.compare("jpg") || !ext.compare("jpeg")) {
            filetype = 2;
        }
    }
    
    std::string fn_normalized = shState->fileSystem().normalize(filename, 1, 1);
    int rc;
    switch (filetype) {
        case 2:
            rc = IMG_SaveJPG(surf, fn_normalized.c_str(), 90);
            break;
        case 1:
            rc = IMG_SavePNG(surf, fn_normalized.c_str());
            break;
        case 0: default:
            rc = SDL_SaveBMP(surf, fn_normalized.c_str());
            break;
    }
    
    if (!p->surface && !p->megaSurface)
        SDL_FreeSurface(surf);
    
    if (rc) throw Exception(Exception::SDLError, "%s", SDL_GetError());
}

void Bitmap::hueChange(int hue)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    if (hasHires()) {
        p->selfHires->hueChange(hue);
        return;
    }

    if ((hue % 360) == 0)
        return;
    
    if (p->megaSurface)
    {
        int widthMult = ceil((float) width() / glState.caps.maxTexSize);
        int tmpWidth = ceil((float) width() / widthMult);
        int heightMult = ceil((float) height() / glState.caps.maxTexSize);
        int tmpHeight = ceil((float) height() / heightMult);
        
        Bitmap *tmp = new Bitmap(tmpWidth, tmpHeight, true);
        IntRect sourceRect = {0, 0, tmpWidth, tmpHeight};
        
        pixman_region16_t originalTainted;
        pixman_region32_t originalTainted32;
        if (p->pixmanUseRegion32)
        {
            pixman_region32_init(&originalTainted32);
            pixman_region32_copy(&originalTainted32, &p->tainted32);
        }
        else
        {
            pixman_region_init(&originalTainted);
            pixman_region_copy(&originalTainted, &p->tainted);
        }
        for (int i = 0; i < widthMult; i++)
        {
            for (int j = 0; j < heightMult; j++)
            {
                tmp->clear();
                p->clearTaintedArea();
                sourceRect.x = tmpWidth * i;
                sourceRect.y = tmpHeight * j;
                tmp->stretchBlt(tmp->rect(), *this, sourceRect, 255);
                tmp->hueChange(hue);
                stretchBlt(sourceRect, *tmp, tmp->rect(), 255);
            }
        }
        delete tmp;
        p->clearTaintedArea();
        if (p->pixmanUseRegion32)
        {
            pixman_region32_copy(&p->tainted32, &originalTainted32);
            pixman_region32_fini(&originalTainted32);
        }
        else
        {
            pixman_region_copy(&p->tainted, &originalTainted);
            pixman_region_fini(&originalTainted);
        }
    }
    else
    {
        TEXFBO newTex = shState->texPool().request(width(), height());
        
        FloatRect texRect(rect());
        
        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(texRect, texRect);
        quad.setColor(Vec4(1, 1, 1, 1));
        
        HueShader &shader = shState->shaders().hue;
        shader.bind();
        /* Shader expects normalized value */
        shader.setHueAdjust(wrapRange(hue, 0, 360) / 360.0f);
        
        FBO::bind(newTex.fbo);
        p->pushSetViewport(shader);
        p->bindTexture(shader, false);
        
        p->blitQuad(quad);
        
        p->popViewport();
        
        TEX::unbind();
        
        shState->texPool().release(p->gl);
        p->gl = newTex;
    }
    
    p->onModified();
}

void Bitmap::drawText(int x, int y,
                      int width, int height,
                      const char *str, int align)
{
    drawText(IntRect(x, y, width, height), str, align);
}

static std::string fixupString(const char *str)
{
    std::string s(str);
    
    /* RMXP actually draws LF as a "missing gylph" box,
     * but since we might have accidentally converted CRs
     * to LFs when editing scripts on a Unix OS, treat them
     * as white space too */
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '\r' || s[i] == '\n')
            s[i] = ' ';
    
    return s;
}

static void applyShadow(SDL_Surface *&in, const SDL_PixelFormat &fm, const SDL_Color &c, int offset)
{
    SDL_Surface *out = SDL_CreateRGBSurface
    (0, in->w+offset, in->h+offset, fm.BitsPerPixel, fm.Rmask, fm.Gmask, fm.Bmask, fm.Amask);
    
    float fr = c.r / 255.0f;
    float fg = c.g / 255.0f;
    float fb = c.b / 255.0f;
    
    /* We allocate an output surface one pixel wider and higher than the input,
     * (implicitly) blit a copy of the input with RGB values set to black into
     * it with x/y offset by 1, then blend the input surface over it at origin
     * (0,0) using the bitmap blit equation (see shader/bitmapBlit.frag) */
    
    for (int y = 0; y < in->h+offset; ++y)
        for (int x = 0; x < in->w+offset; ++x)
        {
            /* src: input pixel, shd: shadow pixel */
            uint32_t src = 0, shd = 0;
            
            /* Output pixel location */
            uint32_t *outP = ((uint32_t*) ((uint8_t*) out->pixels + y*out->pitch)) + x;
            
            if (y < in->h && x < in->w)
                src = ((uint32_t*) ((uint8_t*) in->pixels + y*in->pitch))[x];
            
            if (y >= offset && x >= offset)
                shd = ((uint32_t*) ((uint8_t*) in->pixels + (y-offset)*in->pitch))[x-offset];
            
            /* Set shadow pixel RGB values to 0 (black) */
            shd &= fm.Amask;
            
            if (x < offset || y < offset)
            {
                *outP = src;
                continue;
            }
            
            if (x >= in->w || y >= in->h)
            {
                *outP = shd;
                continue;
            }
            
            /* Input and shadow alpha values */
            uint8_t srcA, shdA;
            srcA = (src & fm.Amask) >> fm.Ashift;
            shdA = (shd & fm.Amask) >> fm.Ashift;
            
            if (srcA == 255 || shdA == 0)
            {
                *outP = src;
                continue;
            }
            
            if (srcA == 0 && shdA == 0)
            {
                *outP = 0;
                continue;
            }
            
            float fSrcA = srcA / 255.0f;
            float fShdA = shdA / 255.0f;
            
            /* Because opacity == 1, co1 == fSrcA */
            float co2 = fShdA * (1.0f - fSrcA);
            /* Result alpha */
            float fa = fSrcA + co2;
            /* Temp value to simplify arithmetic below */
            float co3 = fSrcA / fa;
            
            /* Result colors */
            uint8_t r, g, b, a;
            
            r = clamp<float>(fr * co3, 0, 1) * 255.0f;
            g = clamp<float>(fg * co3, 0, 1) * 255.0f;
            b = clamp<float>(fb * co3, 0, 1) * 255.0f;
            a = clamp<float>(fa, 0, 1) * 255.0f;
            
            *outP = SDL_MapRGBA(&fm, r, g, b, a);
        }
    
    /* Store new surface in the input pointer */
    SDL_FreeSurface(in);
    in = out;
}

/* An implementation of the bitmap blit equation (see shader/bitmapBlit.frag),
 * modified for combining text with its outline. */
static inline void blendText(SDL_Surface *txtSrf, const SDL_Rect &inRect, const SDL_Color &inColor,
                           SDL_Surface *outSrf, const SDL_Rect &outRect, const SDL_Color &outColor, bool hasShadow)
{
    size_t offset = (inRect.x * txtSrf->format->BytesPerPixel) + (inRect.y * txtSrf->pitch);
    uint8_t *txtStart = (uint8_t*)txtSrf->pixels + offset;
    offset = (outRect.x * outSrf->format->BytesPerPixel) + (outRect.y * outSrf->pitch);
    uint8_t *outStart = (uint8_t*)outSrf->pixels + offset;
    
    // SDL_TTF sets every pixel to the same RGB value and just adjusts the alpha
    float txtR = inColor.r;
    float txtG = inColor.g;
    float txtB = inColor.b;
    float outR = outColor.r;
    float outG = outColor.g;
    float outB = outColor.b;
    
    /* SDL_ttf blends the glyphs together, which causes overlapping
     * transparent pixels to get too opaque. RGSS probably does it, too,
     * and you'd probably have to zoom in to see it, but if you do see it
     * then it looks kind of ugly so we'll fix it.
     * I don't know if it can actually happen for non-outline text,
     * but we'll handle it, too, just in case.
     * We don't do it for non-outline text if there's a shadow, because I'm not sure how to do this workaround with shadows. */
    uint32_t fullTxtPixel = SDL_MapRGBA(outSrf->format, inColor.r, inColor.g, inColor.b, inColor.a);
    uint32_t fullOutPixel = SDL_MapRGBA(outSrf->format, outColor.r, outColor.g, outColor.b, outColor.a);
    
    for (int i=0; i < inRect.h; ++i)
    {
        uint32_t *txtPixel = (uint32_t*)(txtStart + i*txtSrf->pitch);
        uint32_t *outPixel = (uint32_t*)(outStart + i*outSrf->pitch);
        for (int j=0; j < inRect.w; ++j)
        {
            uint8_t txtA = (*txtPixel >> txtSrf->format->Ashift) & 0xFF;
            uint8_t outA = (*outPixel >> outSrf->format->Ashift) & 0xFF;
            
            if (txtA >= inColor.a)
            {
                if (hasShadow)
                {
                    *outPixel = *txtPixel;
                }
                else
                {
                    *outPixel = fullTxtPixel;
                }
            } else if (outA == 0) {
                *outPixel = *txtPixel;
            } else if (txtA != 0) {
                /* Use the full text opacity instead of 255. */
                int32_t co1 = (int)txtA * inColor.a;
                int32_t co2 = (int)std::min(outA, outColor.a) * (inColor.a - txtA);
                
                /* Result alpha */
                int32_t fa = co1 + co2;
                
                /* Result colors */
                uint8_t r, g, b, a;
                
                float faInv = 1.0f / fa;
                float co3 = co1 * faInv;
                float co4 = co2 * faInv;

                if (hasShadow)
                {
                    txtR = (*txtPixel >> txtSrf->format->Rshift) & 0xFF;
                    txtG = (*txtPixel >> txtSrf->format->Gshift) & 0xFF;
                    txtB = (*txtPixel >> txtSrf->format->Bshift) & 0xFF;
                }

                // Adding a small number to combat floating point errors.
                r = std::min<int>((txtR * co3 + outR * co4) + 0.001f, 255);
                g = std::min<int>((txtG * co3 + outG * co4) + 0.001f, 255);
                b = std::min<int>((txtB * co3 + outB * co4) + 0.001f, 255);
                
                /* RGSS seems to not round, but our blit shader seemingly does. */
                a = fa / inColor.a;
                
                *outPixel = SDL_MapRGBA(outSrf->format, r, g, b, a);
            } else if (outA > outColor.a) {
                /* SDL_ttf blends the glyphs together, which causes overlapping
                 * transparent pixels to get too opaque. */
                *outPixel = fullOutPixel;
            }
            
            ++txtPixel;
            ++outPixel;
        }
    }
}

void Bitmap::drawText(const IntRect &rect, const char *str, int align)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    // RGSS doesn't let you draw text backwards
    if (rect.w <= 0 || rect.h <= 0 || rect.x >= width() || rect.y >= height() ||
        rect.w < -rect.x || rect.h < -rect.y)
        return;
    
    p->ensureHires(); /* Runa patch #84 */

    if (hasHires()) {
        p->selfHires->guardDisposed();
        p->selfHires->setFont(getFont());

        int rectX = rect.x * p->selfHires->width() / width();
        int rectY = rect.y * p->selfHires->height() / height();
        int rectWidth = rect.w * p->selfHires->width() / width();
        int rectHeight = rect.h * p->selfHires->height() / height();

        p->selfHires->drawText(IntRect(rectX, rectY, rectWidth, rectHeight), str, align);

        return;
    }

    std::string fixed = fixupString(str);
    str = fixed.c_str();
    
    if (*str == '\0')
        return;
    
    if (str[0] == ' ' && str[1] == '\0')
        return;
    
    TTF_Font *sdlFont = p->font->getSdlFontForText(str, 0);
    const Color &fontColor = p->font->getColor();
    const Color &outColor = p->font->getOutColor();
    
    SDL_Color c = fontColor.toSDLColor();
    
    if (c.a == 0)
        return;
    
    // RGSS crops the the text slightly if there's an outline
    int scaledOutlineSize = 0;
    SDL_Color co;
    if (p->font->getOutline()) {
        // Handle high-res for outline.
        if (p->selfLores) {
            scaledOutlineSize = OUTLINE_SIZE * width() / p->selfLores->width();
        } else {
            scaledOutlineSize = OUTLINE_SIZE;
        }
        
        /* RGSS's outline is drawn by blitting a complete set of text four times, offset diagonally.
         * However, this looks very ugly in hires mode, so instead we'll fake the effect by
         * precomputing the final outline and text colors. */
        co = outColor.toSDLColor();

        if (c.a != 255) {
            Debug() << "BUG: Bitmap drawText with outline and translucent text is broken";
        }

        if (c.a != 255 || co.a != 255) {
            /* Step 1: Compute the outline alpha by layering it onto itself */
            uint8_t out_alpha = ((int)co.a * (int)c.a) / 255;
            
            int co1 = out_alpha * 255;
            int co2 = out_alpha * (255 - out_alpha);
            int fa = co1 + co2;
            co.a = (fa + 1 + (fa >> 8)) >> 8;
            /* Use this instead if we decide we want to round 
             * RGSS seems to not round, but our blit shader seemingly does. */
            //co.a = (fa + 128 + ((fa + 128) >> 8)) >> 8;
            
            if (c.a != 255) {
                /* Step 2: Compute the opacity of the outline that would have been drawn behind the text.
                 * In RGSS, there's a 1 pixel wide region at the edge of the text that only has
                 * 2 layers of outline instead of the 4 layers that's behind most of the text,
                 * which combined with the outlines having less opaque corners from how they're drawn
                 * slightly affects the appearance of the text. We can't replicate this in a way that
                 * looks nice in hires mode, however, this will have to be good enough. */
                uint8_t out_alpha_full = co.a; // compute outline alpha - 4 layers
                for (int i = 0; i < 2; ++i) {
                    int co1 = out_alpha * 255;
                    int co2 = out_alpha_full * (255 - out_alpha);
                    int fa = co1 + co2;
                    out_alpha_full = (fa + 1 + (fa >> 8)) >> 8;
                    /* Use this instead if we decide we want to round 
                     * RGSS seems to not round, but our blit shader seemingly does. */
                    //out_alpha_full = (fa + 128 + ((fa + 128) >> 8)) >> 8;
                }
                
                /* Step 3: Calculate the text color using out_alpha_full in place of co.a. */
                int co1 = c.a * 255;
                int co2 = out_alpha_full * (255 - c.a);
                int fa = co1 + co2;
                
                float faInv = 1.0f / fa;
                float co3 = co1 * faInv;
                float co4 = co2 * faInv;
                // Adding a small number to combat floating point errors.
                c.r = std::min<int>((c.r * co3 + co.r * co4) + 0.001f, 255);
                c.g = std::min<int>((c.g * co3 + co.g * co4) + 0.001f, 255);
                c.b = std::min<int>((c.b * co3 + co.g * co4) + 0.001f, 255);
                
                c.a = (fa + 1 + (fa >> 8)) >> 8;
                /* Use this instead if we decide we want to round 
                 * RGSS seems to not round, but our blit shader seemingly does. */
                //c.a = (fa + 128 + ((fa + 128) >> 8)) >> 8;
            }
        }
    }
    int doubleOutlineSize = scaledOutlineSize * 2;
    
    // Use the output of textSize to determine squeezing, since textSize tends to be used to determine
    // rect dimensions.
    // Also use it to determine position, because freetype sometimes treats the last character as
    // being a pixel wider than it should be, and which textSize is currently set to compensate for.
    int alignmentWidth, alignmentHeight;
    {
        const IntRect &text_size = textSize(str);
        alignmentWidth = text_size.w;
        alignmentHeight = text_size.h;
        
        if (!alignmentWidth)
            return;
    }
    
    // Trim the text to only fill double the rect width
    int charLimit = 0;
    float squeezeLimit = 0.5f;
    if (TTF_MeasureUTF8(sdlFont, str, std::min(width() - rect.x, rect.w) / squeezeLimit, nullptr, &charLimit) == 0)
    {
        if (charLimit != fixed.size())
        {
            /* TTF_MeasureUTF8 returns the charLimit in codepoints, not bytes,
             * so we have to calculate where that limit is ourselves.
             * Grabbing a few codepoints past the limit in case the next
             * character is a multi codepoint character.*/
            charLimit += 4;
            for(std::string::iterator it=fixed.begin(); it!=fixed.end() && *it != '\0'; ++it)
            {
                /* The first byte of a multibyte character starts with the first
                 * two bits set to 11, with subsequent bytes starting with 10.
                 * Single byte characters start with 0.*/
                if ((*it & 0xC0) != 0x80)
                {
                    if (charLimit-- == 0)
                    {
                        *it = '\0';
                        break;
                    }
                }
            }
        }
    }
    
    SDL_Surface *txtSurf;
    
    if (p->font->isSolid())
        txtSurf = TTF_RenderUTF8_Solid(sdlFont, str, c);
    else
        txtSurf = TTF_RenderUTF8_Blended(sdlFont, str, c);
    
    if (!txtSurf)
        throw Exception(Exception::SDLError, "Error creating text: %s",
                        SDL_GetError());
    
    p->ensureFormat(txtSurf, SDL_PIXELFORMAT_ABGR8888);
    
    if (p->font->getShadow())
    {
        int scaledShadowSize = 1;
        if (p->selfLores) {
            scaledShadowSize = scaledShadowSize * width() / p->selfLores->width();
        }

        applyShadow(txtSurf, *p->format, c, scaledShadowSize);
    }
    
    int alignX = rect.x;
    
    switch (align)
    {
        default:
        case Left :
            break;
            
        case Center :
            // Yes, half of the outline size.
            alignX += (rect.w - (alignmentWidth + scaledOutlineSize)) / 2;
            break;
            
        case Right :
            // I don't know why it's double the outline size, but it is.
            alignX += rect.w - alignmentWidth - doubleOutlineSize;
            break;
    }
    
    if (alignX < rect.x)
        alignX = rect.x;
    
    int alignY = rect.y + ((rect.h - alignmentHeight) / 2) - scaledOutlineSize;
    
    alignY = std::max(alignY, rect.y);
    
    /* FIXME: RGSS begins squeezing the text before it fills the rect.
     * While this is extremely undesirable, a number of games will understandably
     * have made the rects bigger to compensate, so we should probably match it */
    float squeeze = (float) rect.w / alignmentWidth;
    
    squeeze = clamp(squeeze, squeezeLimit, 1.0f);

    if (scaledOutlineSize)
    {
        SDL_Surface *outline;
        TTF_Font *sdlOutline;
        try {
            sdlOutline = p->font->getSdlFontForText(str, scaledOutlineSize);
        } catch (const Exception &e) {
            SDL_FreeSurface(txtSurf);
            throw e;
        }
        if (p->font->isSolid())
            outline = TTF_RenderUTF8_Solid(sdlOutline, str, co);
        else
            outline = TTF_RenderUTF8_Blended(sdlOutline, str, co);
        
        if (!outline) {
            SDL_FreeSurface(txtSurf);
            throw Exception(Exception::SDLError, "Error creating text outline: %s",
                            SDL_GetError());
        }
        
        p->ensureFormat(outline, SDL_PIXELFORMAT_ABGR8888);

        // Enterbrain's runtime crops the top row and left column of the text
        // when blitting it onto the outline. We allow the user to optionally
        // disable this cropping, since it's arguably quite ugly.
        int outlineCropUndo = shState->config().fontOutlineCrop ? 0 : scaledOutlineSize;

        /* outline should always be at least doubleOutlineSize bigger than txtSurf,
         * but we may as well validate it here anyway. */
        SDL_Rect inRect = {scaledOutlineSize - outlineCropUndo, scaledOutlineSize - outlineCropUndo,
                           std::min<int>({(int)(rect.w / squeeze) - doubleOutlineSize,
                                          txtSurf->w - scaledOutlineSize,
                                          outline->w - doubleOutlineSize
                                         }) + outlineCropUndo,
                           std::min<int>({rect.h - doubleOutlineSize,
                                          txtSurf->h - scaledOutlineSize,
                                          outline->h - doubleOutlineSize
                                         }) + outlineCropUndo};
        SDL_Rect outRect = {doubleOutlineSize - outlineCropUndo, doubleOutlineSize - outlineCropUndo, 0, 0};
        
        blendText(txtSurf, inRect, c, outline, outRect, co, p->font->getShadow());
        SDL_FreeSurface(txtSurf);
        txtSurf = outline;
    }
    
    IntRect destRect(alignX, alignY,
                    std::min(rect.w, (int)(txtSurf->w * squeeze)),
                    std::min(rect.h, txtSurf->h));
    
    destRect.w = std::min(destRect.w, width() - destRect.x);
    destRect.h = std::min(destRect.h, height() - destRect.y);
    
    IntRect sourceRect(scaledOutlineSize, scaledOutlineSize, destRect.w / squeeze, destRect.h);
    
    /* Runa: RUNA-667 -- squeeze hires text on the CPU, not on the GPU.
     *
     * BLACK SOULS II's teleport list (a 108px-wide Window_Command of 9-12
     * character names) showed the WRONG NAME in some rows with High-resolution
     * text on: only rows with squeeze < 1.0, never an unsqueezed row. The
     * RUNA-667 diagnostic proved every draw call was right (correct string,
     * a distinct hash per rendered surface, correct row y), so the wrong
     * pixels appear after rendering, in the scaled upload-then-blit below that
     * goes through the shared gpTexFBO scratch texture: consecutive draws
     * re-upload that one texture while earlier blits from it are still
     * pending, and the rows read a later row's text.
     *
     * An unsqueezed draw takes the direct TEX::uploadSubImage path (no scratch
     * texture, no blit) and is never wrong. So squeeze the text into a surface
     * of exactly the destination size here and let it take that same path.
     * Hires only: lores text keeps the existing route. */
    bool squeezedOnCpu = false;
    if (p->selfLores && squeeze != 1.0f)
    {
        SDL_Rect sr = { sourceRect.x, sourceRect.y, sourceRect.w, sourceRect.h };
        sr.w = std::min(sr.w, txtSurf->w - sr.x);
        sr.h = std::min(sr.h, txtSurf->h - sr.y);

        if (sr.w > 0 && sr.h > 0 && destRect.w > 0 && destRect.h > 0)
        {
            SDL_Surface *squeezed = SDL_CreateRGBSurfaceWithFormat(0, destRect.w, destRect.h, 32,
                                                                   SDL_PIXELFORMAT_ABGR8888);
            if (squeezed && SDL_SoftStretchLinear(txtSurf, &sr, squeezed, nullptr) == 0)
            {
                SDL_FreeSurface(txtSurf);
                txtSurf = squeezed;
                sourceRect = IntRect(0, 0, destRect.w, destRect.h);
                squeezedOnCpu = true;
            }
            else if (squeezed)
            {
                SDL_FreeSurface(squeezed);
            }
        }
    }

    Bitmap txtBitmap(txtSurf, nullptr, true);
    bool smooth = squeeze != 1.0f && !squeezedOnCpu;
    stretchBlt(destRect, txtBitmap, sourceRect, 255, smooth);
}

/* http://www.lemoda.net/c/utf8-to-ucs2/index.html */
static uint16_t utf8_to_ucs2(const char *_input,
                             const char **end_ptr)
{
    const unsigned char *input =
    reinterpret_cast<const unsigned char*>(_input);
    *end_ptr = _input;
    
    if (input[0] == 0)
        return -1;
    
    if (input[0] < 0x80)
    {
        *end_ptr = _input + 1;
        
        return input[0];
    }
    
    if ((input[0] & 0xE0) == 0xE0)
    {
        if (input[1] == 0 || input[2] == 0)
            return -1;
        
        *end_ptr = _input + 3;
        
        return (input[0] & 0x0F)<<12 |
        (input[1] & 0x3F)<<6  |
        (input[2] & 0x3F);
    }
    
    if ((input[0] & 0xC0) == 0xC0)
    {
        if (input[1] == 0)
            return -1;
        
        *end_ptr = _input + 2;
        
        return (input[0] & 0x1F)<<6  |
        (input[1] & 0x3F);
    }
    
    return -1;
}

IntRect Bitmap::textSize(const char *str)
{
    guardDisposed();
    
    GUARD_ANIMATED;
    
    // TODO: High-res Bitmap textSize not implemented, but I think it's the same as low-res?
    // Need to double-check this.

    TTF_Font *sdlFont = p->font->getSdlFontForText(str, 0);

    // freetype sometimes treats the last character of the string as being
    // a pixel wider than it should be. Adding a space at the end and then
    // removing it's width should make character-by-character text
    // more accurate.
    std::string fixed = fixupString(str) + " ";

    int w, h;
    TTF_SizeUTF8(sdlFont, fixed.c_str(), &w, &h);

    // Runa: H9 (setText perf investigation, 2026-07-29) -- the width of a
    // lone space glyph only depends on sdlFont AND its current style
    // (bold/italic), so this is cached keyed on both, not sdlFont alone.
    // getFormattedText (the shared Essentials text layout routine
    // used by every window type) calls Bitmap#text_size once per
    // character while wrapping text, making this a hot per-character
    // path -- caching removes one of the two TTF_SizeUTF8 calls (a real
    // FreeType glyph-metrics computation, not a cheap lookup) from every
    // single invocation.
    //
    // Caught in code review: an earlier version keyed this cache by
    // sdlFont alone. Font::getSdlFont() (font.cpp) unconditionally calls
    // TTF_SetFontStyle(*font, style) on EVERY call, restyling the same
    // pooled TTF_Font* in place whenever a Font instance's bold/italic
    // state differs from what last touched that pointer (fonts are
    // pooled per family/size/outline slot, shared across every Font
    // object with that combination -- see SharedFontState::getFont).
    // TTF_SetFontStyle changes real glyph metrics (bold adds glyph
    // overhang, italic applies a skew), so the same pointer address can
    // legitimately report a different space width moments apart. Reading
    // TTF_GetFontStyle(sdlFont) right here (immediately after
    // getSdlFont() already applied the current style) reflects the
    // ACTUAL style just set, so keying on (pointer, style) can never
    // observe a stale value -- this avoids re-deriving style from
    // p->font's bold/italic flags independently, which would drift if
    // font.cpp's style computation ever changes.
    //
    // Second gap caught in code review: this cache is a process-lifetime
    // static, but Runa can start/stop a played game's RGSS session
    // (and therefore its SharedFontState) multiple times within one app
    // process (Library -> play game A -> back -> play game B, no app
    // restart). ~SharedFontState() TTF_CloseFonts every pooled handle;
    // the next session's freshly-opened fonts can land at the same
    // now-freed heap address, with the common default style (0) --
    // which would silently hit this cache with an unrelated, stale
    // width. Guarded against by clearing the whole cache whenever
    // SharedFontState's generation() (font.cpp/font.h) changes.
    static std::map<std::pair<TTF_Font*, int>, int> spaceWidthCache;
    static unsigned long spaceWidthCacheGeneration = 0;
    unsigned long curGeneration = shState->fontState().generation();
    if (curGeneration != spaceWidthCacheGeneration) {
        spaceWidthCache.clear();
        spaceWidthCacheGeneration = curGeneration;
    }
    int currentStyle = TTF_GetFontStyle(sdlFont);
    std::pair<TTF_Font*, int> cacheKey(sdlFont, currentStyle);
    int ws;
    auto cached = spaceWidthCache.find(cacheKey);
    if (cached != spaceWidthCache.end()) {
        ws = cached->second;
    } else {
        TTF_SizeUTF8(sdlFont, " ", &ws, 0);
        spaceWidthCache[cacheKey] = ws;
    }
    w -= ws;
    
    /* If str is one character long, *endPtr == 0 */
    const char *endPtr;
    uint16_t ucs2 = utf8_to_ucs2(str, &endPtr);
    
    /* For cursive characters, returning the advance
     * as width yields better results */
    if (p->font->getItalic() && *endPtr == '\0')
        TTF_GlyphMetrics(sdlFont, ucs2, 0, 0, 0, 0, &w);

    if (shState->config().fontHeightReporting == 0) {
        if(!w) {
            h = 0;
        } else {
            /* RGSS normalizes the reported heights.
             * Note that this may result in the bottoms
             * of some characters being cut off.
             *
             * Runa: never let the reported font height be SMALLER than
             * what actually got measured above -- see patch #19 in
             * build-mkxpz.sh. Some community-made fonts have malformed
             * OS/2 metrics (e.g. a negative descent) that make
             * TTF_FontHeight() return far less than real rendered
             * content needs, which Bitmap::drawText() then silently
             * clips to. Taking the larger of the two is a no-op for
             * any font whose metrics are sane (the intended case this
             * normalization exists for) and only changes behavior for
             * the broken-metrics case, eliminating the clip. */
             h = std::max(h, TTF_FontHeight(sdlFont));
        }
    }
    
    return IntRect(0, 0, w, h);
}

DEF_ATTR_RD_SIMPLE(Bitmap, Font, Font&, *p->font)

void Bitmap::setFont(Font &value)
{
    *p->font = value;
}

void Bitmap::setInitFont(Font *value)
{
    if (value != &shState->defaultFont()) {
        if (p->selfLores)
            value->setHiresMult((float)width() / (float)p->selfLores->width());
        else
            value->setHiresMult(1.0f);
    }

    p->font = value;
}

TEXFBO &Bitmap::getGLTypes() const
{
    return p->getGLTypes();
}

SDL_Surface *Bitmap::surface() const
{
    if (hasHires()) {
        Debug() << "BUG: Called surface() on low-res Bitmap; graphics quality will be degraded.";
    }

    /* Runa: H2 (xp-performance-audit-2026-07-23.md) -- resync a
     * partially-stale cache before handing it to a caller (e.g.
     * addFrame(), which uploads this straight to a GPU texture) -- same
     * reasoning as getPixel/getRaw/saveToFile above. */
    if (p->surface && p->surfaceHasDirtyRect)
        createSurface();

    return p->surface;
}

SDL_Surface *Bitmap::megaSurface() const
{
    if (hasHires()) {
        Debug() << "BUG: Called megaSurface() on low-res Bitmap; graphics quality will be degraded.";
    }

    return p->megaSurface;
}

void Bitmap::ensureNonMega() const
{
    if (isDisposed())
        return;
    
    GUARD_MEGA;
}

void Bitmap::ensureNonAnimated() const
{
    if (isDisposed())
        return;
    
    GUARD_ANIMATED;
}

void Bitmap::ensureAnimated() const
{
    if (isDisposed())
        return;
    
    GUARD_UNANIMATED;
}

void Bitmap::stop()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    if (!p->animation.playing) return;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap stop not implemented";
    }

    p->animation.stop();
}

void Bitmap::play()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    if (p->animation.playing) return;

    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap play not implemented";
    }

    p->animation.play();
}

bool Bitmap::isPlaying() const
{
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap isPlaying not implemented";
    }

    if (!p->animation.playing)
        return false;
    
    if (p->animation.loop)
        return true;
    
    return p->animation.currentFrameIRaw() < p->animation.frames.size();
}

void Bitmap::gotoAndStop(int frame)
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap gotoAndStop not implemented";
    }

    p->animation.stop();
    p->animation.seek(frame);
}
void Bitmap::gotoAndPlay(int frame)
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap gotoAndPlay not implemented";
    }

    p->animation.stop();
    p->animation.seek(frame);
    p->animation.play();
}

int Bitmap::numFrames() const
{
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap numFrames not implemented";
    }

    if (!p->animation.enabled) return 1;
    return (int)p->animation.frames.size();
}

int Bitmap::currentFrameI() const
{
    guardDisposed();
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap currentFrameI not implemented";
    }

    if (!p->animation.enabled) return 0;
    return p->animation.currentFrameI();
}

int Bitmap::addFrame(Bitmap &source, int position)
{
    guardDisposed();
    source.guardDisposed();
    
    GUARD_MEGA;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap addFrame dest not implemented";
    }

    if (source.hasHires()) {
        Debug() << "BUG: High-res Bitmap addFrame source not implemented";
    }

    if (source.height() != height() || source.width() != width())
        throw Exception(Exception::MKXPError, "Animations with varying dimensions are not supported (%ix%i vs %ix%i)",
                        source.width(), source.height(), width(), height());
    
    TEXFBO newframe = shState->texPool().request(source.width(), source.height());
    
    // Convert the bitmap into an animated bitmap if it isn't already one
    if (!p->animation.enabled) {
        p->animation.width = p->gl.width;
        p->animation.height = p->gl.height;
        p->animation.enabled = true;
        p->animation.lastFrame = 0;
        p->animation.playTime = 0;
        p->animation.startTime = 0;
        
        if (p->animation.fps <= 0)
            p->animation.fps = shState->graphics().getFrameRate();
        
        p->animation.frames.push_back(p->gl);
        
        if (p->surface)
        {
            SDL_FreeSurface(p->surface);
            p->surface = 0;
        }
        p->gl = TEXFBO();
    }
    
    if (source.surface()) {
        TEX::bind(newframe.tex);
        TEX::uploadImage(source.width(), source.height(), source.surface()->pixels, GL_RGBA);
        SDL_FreeSurface(p->surface);
        p->surface = 0;
    }
    else {
        GLMeta::blitBegin(newframe, false, SameScale);
        GLMeta::blitSource(source.getGLTypes(), SameScale);
        GLMeta::blitRectangle(rect(), rect());
        GLMeta::blitEnd();
    }
    
    int ret;
    
    if (position < 0) {
        p->animation.frames.push_back(newframe);
        ret = (int)p->animation.frames.size();
    }
    else {
        p->animation.frames.insert(p->animation.frames.begin() + clamp(position, 0, (int)p->animation.frames.size()), newframe);
        ret = position;
    }
    
    return ret;
}

void Bitmap::removeFrame(int position) {
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap removeFrame not implemented";
    }

    int pos = (position < 0) ? (int)p->animation.frames.size() - 1 : clamp(position, 0, (int)(p->animation.frames.size() - 1));
    shState->texPool().release(p->animation.frames[pos]);
    p->animation.frames.erase(p->animation.frames.begin() + pos);
    
    // Change the animated bitmap back to a normal one if there's only one frame left
    if (p->animation.frames.size() == 1) {
        
        p->animation.enabled = false;
        p->animation.playing = false;
        p->animation.width = 0;
        p->animation.height = 0;
        p->animation.lastFrame = 0;
        
        p->gl = p->animation.frames[0];
        p->animation.frames.erase(p->animation.frames.begin());
        
        FBO::bind(p->gl.fbo);
        taintArea(rect());
    }
}

void Bitmap::nextFrame()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap nextFrame not implemented";
    }

    stop();
    if ((uint32_t)p->animation.lastFrame >= p->animation.frames.size() - 1)  {
        if (!p->animation.loop) return;
        p->animation.lastFrame = 0;
        return;
    }
    
    p->animation.lastFrame++;
}

void Bitmap::previousFrame()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap previousFrame not implemented";
    }

    stop();
    if (p->animation.lastFrame <= 0) {
        if (!p->animation.loop) {
            p->animation.lastFrame = 0;
            return;
        }
        p->animation.lastFrame = (int)p->animation.frames.size() - 1;
        return;
    }
    
    p->animation.lastFrame--;
}

void Bitmap::setAnimationFPS(float FPS)
{
    guardDisposed();
    
    GUARD_MEGA;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap setAnimationFPS not implemented";
    }

    bool restart = p->animation.playing;
    p->animation.stop();
    p->animation.fps = (FPS < 0) ? 0 : FPS;
    if (restart) p->animation.play();
}

std::vector<TEXFBO> &Bitmap::getFrames() const
{
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap getFrames not implemented";
    }

    return p->animation.frames;
}

float Bitmap::getAnimationFPS() const
{
    guardDisposed();
    
    GUARD_MEGA;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap getAnimationFPS not implemented";
    }

    return p->animation.fps;
}

void Bitmap::setLooping(bool loop)
{
    guardDisposed();
    
    GUARD_MEGA;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap setLooping not implemented";
    }

    p->animation.loop = loop;
}

bool Bitmap::getLooping() const
{
    guardDisposed();
    
    GUARD_MEGA;
    
    if (hasHires()) {
        Debug() << "BUG: High-res Bitmap getLooping not implemented";
    }

    return p->animation.loop;
}

void Bitmap::kglInvert()
{
    guardDisposed();
    GUARD_ANIMATED;

    if (hasHires()) {
        p->selfHires->kglInvert();
        return;
    }

    if (isMega()) {
        for (size_t i = 0; i < (size_t)p->megaSurface->w * (size_t)p->megaSurface->h; ++i) {
            for (size_t j = 0; j < 3; ++j) {
                ((uint8_t *)p->megaSurface->pixels)[4 * i + j] = ~((uint8_t *)p->megaSurface->pixels)[4 * i + j];
            }
        }
    } else {
        TEXFBO newTex = shState->texPool().request(width(), height());

        FloatRect texRect(rect());

        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(texRect, texRect);
        quad.setColor(Vec4(1, 1, 1, 1));

        KglInvertShader &shader = shState->shaders().kglInvert;
        shader.bind();

        FBO::bind(newTex.fbo);
        p->pushSetViewport(shader);
        p->bindTexture(shader, false);

        p->blitQuad(quad);

        p->popViewport();

        TEX::unbind();

        shState->texPool().release(p->gl);
        p->gl = newTex;
    }

    p->onModified();
}

void Bitmap::kglCompressAlpha()
{
    guardDisposed();
    GUARD_ANIMATED;

    if (hasHires()) {
        p->selfHires->kglInvert();
        return;
    }

    if (isMega()) {
        for (size_t i = 0; i < (size_t)p->megaSurface->w * (size_t)p->megaSurface->h; ++i) {
            for (size_t j = 0; j < 3; ++j) {
                ((uint8_t *)p->megaSurface->pixels)[4 * i + j] =
                    std::round(((float)((uint8_t *)p->megaSurface->pixels)[4 * i + 3] / 255.0f) * ((uint8_t *)p->megaSurface->pixels)[4 * i + j]);
            }
            ((uint8_t *)p->megaSurface->pixels)[4 * i + 3] = 0;
        }
    } else {
        TEXFBO newTex = shState->texPool().request(width(), height());

        FloatRect texRect(rect());

        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(texRect, texRect);
        quad.setColor(Vec4(1, 1, 1, 1));

        KglCompressAlphaShader &shader = shState->shaders().kglCompressAlpha;
        shader.bind();

        FBO::bind(newTex.fbo);
        p->pushSetViewport(shader);
        p->bindTexture(shader, false);

        p->blitQuad(quad);

        p->popViewport();

        TEX::unbind();

        shState->texPool().release(p->gl);
        p->gl = newTex;
    }

    p->onModified();
}

int Bitmap::kglShadowShaderH(int x1, int x2, int y, bool soft)
{
    guardDisposed();
    GUARD_ANIMATED;

    if (hasHires()) {
        return p->selfHires->kglShadowShaderH(x1 * p->selfHires->width() / width(), x2 * p->selfHires->width() / width(), y * p->selfHires->height() / height(), soft);
    }

    int w = width();
    int h = height();

    if (y < 0 || y >= h || y == h / 2) {
        return 111;
    }

    if (w <= 0 || h <= 0) {
        return 1;
    }

    x1 = clamp(x1, 0, w - 1);
    x2 = clamp(x2, 0, w - 1);

    int x_center = w / 2;
    int y_center = h / 2;

    double slope1 = (double)(x1 - x_center) / (double)(y - y_center);
    double slope2 = (double)(x2 - x_center) / (double)(y - y_center);

    if (isMega()) {
        uint32_t *shadowbuffer = (uint32_t *)p->megaSurface->pixels;

        int y_start, y_end;
        if (y < y_center) {
            y_start = 0;
            y_end = y - 1;
        } else {
            y_start = y;
            y_end = h - 1;
        }

        for (int i = y_start; i <= y_end; ++i) {
            double x_start_raw = std::round(slope1 * (double)(i - y_center) + (double)x_center);
            double x_end_raw = std::round(slope2 * (double)(i - y_center) + (double)x_center + 0.2f); // The original shader contains a +0.2 adjustment factor for some reason

            int x_start = (int)clamp(x_start_raw, 0., (double)w + 3.);
            int x_end = (int)clamp(x_end_raw, -4., x2 < x_center ? (double)x2 - 1. : (double)w - 1.); // This bounds check is incorrect but is consistent with the original shader

            if (x_start <= x_end) {
                std::memset(
                    shadowbuffer + (size_t)w * (size_t)i + (size_t)x_start,
                    0,
                    (size_t)4 * ((size_t)x_end - (size_t)x_start + (size_t)1)
                );
            }

            if (soft) {
                for (int j = 3; j >= 1; --j) {
                    if (
                        (x1 < x_center ? x_start - j < 0 : x_start - j < x1) // This bounds check is incorrect but is consistent with the original shader
                            || (x2 < x_center ? x_start - j >= x2 : x_start - j >= w) // This bounds check is incorrect but is consistent with the original shader
                    ) {
                        continue;
                    }
                    uint32_t *pixel = shadowbuffer + (size_t)w * (size_t)i + (size_t)x_start - (size_t)j;
                    for (size_t k = 0; k < 3; ++k) {
                        ((uint8_t *)pixel)[k] = std::lround((double)((uint8_t *)pixel)[k] * ((double)j / (double)4));
                    }
                }

                if (x2 != x_center) {
                    for (int j = 1; j <= 3; ++j) {
                        if (
                            (x1 < x_center ? x_end < -j : x_end < x1 - j) // This bounds check is incorrect but is consistent with the original shader
                                || (x2 < x_center ? x_end >= x2 - j : x_end >= w - j) // This bounds check is incorrect but is consistent with the original shader
                        ) {
                            continue;
                        }
                        uint32_t *pixel = shadowbuffer + (size_t)w * (size_t)i + (size_t)x_end + (size_t)j;
                        for (size_t k = 0; k < 3; ++k) {
                            ((uint8_t *)pixel)[k] = std::lround((double)((uint8_t *)pixel)[k] * ((double)j / (double)4));
                        }
                    }
                }
            }
        }
    } else {
        TEXFBO newTex = shState->texPool().request(width(), height());

        FloatRect texRect(rect());

        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(texRect, texRect);
        quad.setColor(Vec4(1, 1, 1, 1));

        KglShadowShaderH &shader = shState->shaders().kglShadowH;
        shader.bind();
        shader.setParams(x1, x2, y, soft, w, h, x_center, y_center, slope1, slope2);

        FBO::bind(newTex.fbo);
        p->pushSetViewport(shader);
        p->bindTexture(shader, false);

        p->blitQuad(quad);

        p->popViewport();

        TEX::unbind();

        shState->texPool().release(p->gl);
        p->gl = newTex;
    }

    p->onModified();

    return 1;
}

int Bitmap::kglShadowShaderV(int y1, int y2, int x, bool wall, bool soft)
{
    guardDisposed();
    GUARD_ANIMATED;

    if (hasHires()) {
        return p->selfHires->kglShadowShaderV(y1 * p->selfHires->height() / height(), y2 * p->selfHires->height() / height(), x * p->selfHires->width() / width(), wall, soft);
    }

    int w = width();
    int h = height();

    if (x < 0 || x >= h || x == w / 2) {
        return 111;
    }

    if (w <= 0 || h <= 0) {
        return 1;
    }

    y1 = clamp(y1, 0, h - 1);
    y2 = clamp(y2, 0, h - 1);

    int x_center = w / 2;
    int y_center = h / 2;

    double slope1 = (double)(y1 - y_center) / (double)(x - x_center);
    double slope2 = (double)(y2 - y_center) / (double)(x - x_center);

    if (isMega()) {
        uint32_t *shadowbuffer = (uint32_t *)p->megaSurface->pixels;

        int x_start, x_end;
        if (x < x_center) {
            x_start = 0;
            x_end = x - 1;
        } else {
            x_start = x;
            x_end = w - 1;
        }

        for (int i = x_start; i <= x_end; ++i) {
            double y_start_raw = std::round(slope1 * (double)(i - x_center) + (double)y_center);
            double y_end_raw = std::round(slope2 * (double)(i - x_center) + (double)y_center + 0.2f); // The original shader contains a +0.2 adjustment factor for some reason

            int y_start = wall && y1 >= y_center ? y1 : (int)clamp(y_start_raw, 0., (double)h + 3.);
            int y_end = wall && y2 >= y_center ? y2 - 1 : (int)clamp(y_end_raw, -4., y2 < y_center ? (double)y2 - 1. : (double)h - 1.); // This bounds check is incorrect but is consistent with the original shader

            if (y_start <= y_end) {
                for (int j = y_start; j <= y_end; ++j) {
                    shadowbuffer[(size_t)w * (size_t)j + (size_t)i] = 0;
                }
            }

            if (soft) {
                if (!wall || y1 < y_center) {
                    for (int j = 3; j >= 1; --j) {
                        if (
                            (y1 < y_center ? y_start - j < 0 : y_start - j < y1) // This bounds check is incorrect but is consistent with the original shader
                                || (y2 < y_center ? y_start - j >= y2 : y_start - j >= h) // This bounds check is incorrect but is consistent with the original shader
                        ) {
                            continue;
                        }
                        uint32_t *pixel = shadowbuffer + (size_t)w * ((size_t)y_start - (size_t)j) + (size_t)i;
                        for (size_t k = 0; k < 3; ++k) {
                            ((uint8_t *)pixel)[k] = std::lround((double)((uint8_t *)pixel)[k] * ((double)j / (double)4));
                        }
                    }
                }

                if (y2 != y_center && (!wall || y2 < y_center)) {
                    for (int j = 1; j <= 3; ++j) {
                        if (
                            (y1 < y_center ? y_end < -j : y_end < y1 - j) // This bounds check is incorrect but is consistent with the original shader
                                || (y2 < y_center ? y_end >= y2 - j : y_end >= h - j) // This bounds check is incorrect but is consistent with the original shader
                        ) {
                            continue;
                        }
                        uint32_t *pixel = shadowbuffer + (size_t)w * ((size_t)y_end + (size_t)j) + (size_t)i;
                        for (size_t k = 0; k < 3; ++k) {
                            ((uint8_t *)pixel)[k] = std::lround((double)((uint8_t *)pixel)[k] * ((double)j / (double)4));
                        }
                    }
                }
            }
        }
    } else {
        TEXFBO newTex = shState->texPool().request(width(), height());

        FloatRect texRect(rect());

        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(texRect, texRect);
        quad.setColor(Vec4(1, 1, 1, 1));

        KglShadowShaderV &shader = shState->shaders().kglShadowV;
        shader.bind();
        shader.setParams(y1, y2, x, wall, soft, w, h, x_center, y_center, slope1, slope2);

        FBO::bind(newTex.fbo);
        p->pushSetViewport(shader);
        p->bindTexture(shader, false);

        p->blitQuad(quad);

        p->popViewport();

        TEX::unbind();

        shState->texPool().release(p->gl);
        p->gl = newTex;
    }

    p->onModified();

    return 1;
}

void Bitmap::bindTex(ShaderBase &shader, bool substituteLoresSize)
{
    // Hires mode is handled by p->bindTexture.

    p->bindTexture(shader, substituteLoresSize);
}

void Bitmap::taintArea(const IntRect &rect)
{
    if (hasHires()) {
        int destX, destY, destWidth, destHeight;
        destX = rect.x * p->selfHires->width() / width();
        destY = rect.y * p->selfHires->height() / height();
        destWidth = rect.w * p->selfHires->width() / width();
        destHeight = rect.h * p->selfHires->height() / height();

        p->selfHires->taintArea(IntRect(destX, destY, destWidth, destHeight));
    }

    p->addTaintedArea(rect);
}

int Bitmap::maxSize(){
    return glState.caps.maxTexSize;
}

void Bitmap::assumeRubyGC()
{
    p->assumingRubyGC = true;
}

void Bitmap::releaseResources()
{
    if (p->selfHires && !p->assumingRubyGC) {
        delete p->selfHires;
    }
    delete p->ownedHiresFont; /* Runa patch #84: after its companion */
    p->ownedHiresFont = nullptr;

    if (p->megaSurface)
        SDL_FreeSurface(p->megaSurface);
    if (p->surface)
        SDL_FreeSurface(p->surface);
    else if (p->animation.enabled) {
        p->animation.enabled = false;
        p->animation.playing = false;
        for (TEXFBO &tex : p->animation.frames)
            shState->texPool().release(tex);
    }
    else
        shState->texPool().release(p->gl);
    
    delete p;
}

void Bitmap::loresDisposal()
{
    loresDispCon.disconnect();
    dispose();
}
