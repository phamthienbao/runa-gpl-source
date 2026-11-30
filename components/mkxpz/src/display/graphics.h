/*
** graphics.h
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

#ifndef GRAPHICS_H
#define GRAPHICS_H

#include "util.h"

#include <atomic>

class Scene;
class Bitmap;
class Disposable;
struct RGSSThreadData;
struct GraphicsPrivate;
struct AtomicFlag;
struct THEORAPLAY_VideoFrame;
struct Movie;

/* Runa: engine-level turbo / fast-forward (RUNA-360).
 *
 * Multiplies the FPS limiter's target rate, so game logic advances N times
 * faster in wall-clock terms without the game itself knowing anything about
 * it. 1.0 = normal speed.
 *
 * Deliberately a free global rather than a Graphics member: it is written
 * from the UI thread (gamepad overlay tap) and read once per frame by
 * Graphics::update() on the RGSS thread. A member would force the writer to
 * dereference shState, which can be torn down concurrently while a session
 * is shutting down -- an atomic global has process lifetime and needs no
 * session guard on the writer side at all.
 *
 * Set it via mkxpz_set_speed_multiplier() (which clamps); read it back via
 * mkxpz_get_speed_multiplier(). */
extern std::atomic<double> runa_speed_multiplier;

/* Runa: battery saver -- present only every Nth composed frame (RUNA-557).
 * 1 = off (every frame presented), 2 = every other, 3 = every third.
 *
 * The counterpart to runa_speed_multiplier above and deliberately the same
 * shape: a free atomic global written from the UI thread and read on the RGSS
 * thread, for the identical teardown-safety reason.
 *
 * This skips only the GPU composite/blit/present. Game LOGIC is untouched --
 * frameCount still advances once per Graphics::update, the FPS limiter still
 * paces every frame, and notifyFrame() still fires -- so no game changes
 * speed, whether it paces off Graphics.frame_count or off System.uptime.
 * That is the whole design constraint; see redrawScreen().
 *
 * Set via mkxpz_set_render_divisor() (which clamps); read back with
 * mkxpz_get_render_divisor(). */
extern std::atomic<int> runa_render_divisor;

class Graphics
{
public:
    double getDelta();
    double lastUpdate();
    
	void update(bool checkForShutdown = true);
	void freeze();
	void transition(int duration = 8,
	                const char *filename = "",
	                int vague = 40);
	void frameReset();

	DECL_ATTR( FrameRate,  int )
	DECL_ATTR( FrameCount, int )
	DECL_ATTR( Brightness, int )

	void wait(int duration);
	void fadeout(int duration);
	void fadein(int duration);

	Bitmap *snapToBitmap();

	int width() const;
	int height() const;
	int widthHires() const;
	int heightHires() const;
	bool isPingPongFramebufferActive() const;
    int displayContentWidth() const;
    int displayContentHeight() const;
    int displayWidth() const;
    int displayHeight() const;
	void resizeScreen(int width, int height);
    void resizeWindow(int width, int height, bool center=false);
	void drawMovieFrame(const THEORAPLAY_VideoFrame* video, Bitmap *videoBitmap);
	bool updateMovieInput(Movie *movie);
	void playMovie(const char *filename, int volume, bool skippable);
	void screenshot(const char *filename);

	void reset();
    void center();

    /* Non-standard extension */
    DECL_ATTR( Fullscreen, bool )
    DECL_ATTR( ShowCursor, bool )
    DECL_ATTR( Scale,    double )
    DECL_ATTR( Frameskip, bool )
    DECL_ATTR( FixedAspectRatio, bool )
    DECL_ATTR( SmoothScaling, int )
    DECL_ATTR( IntegerScaling, bool )
    DECL_ATTR( LastMileScaling, bool )
    DECL_ATTR( Threadsafe, bool )
    double averageFrameRate();

	/* <internal> */
	Scene *getScreen() const;
	/* Repaint screen with static image until exitCond
	 * is set. Observes reset flag on top of shutdown
	 * if "checkReset" */
	void repaintWait(const AtomicFlag &exitCond,
	                 bool checkReset = true);
    
    void lock(bool force = false);
    void unlock(bool force = false);

private:
	Graphics(RGSSThreadData *data);
	~Graphics();

	void addDisposable(Disposable *);
	void remDisposable(Disposable *);

	friend struct SharedStatePrivate;
	friend class Disposable;

	GraphicsPrivate *p;
};

#define GFX_LOCK shState->graphics().lock()
#define GFX_UNLOCK shState->graphics().unlock()

#endif // GRAPHICS_H
