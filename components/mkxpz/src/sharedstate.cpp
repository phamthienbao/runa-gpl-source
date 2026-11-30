/*
** sharedstate.cpp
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

#include "sharedstate.h"

#include "util.h"
#include "filesystem.h"
#include "graphics.h"
#include "input.h"
#include "audio.h"
#include "glstate.h"
#include "shader.h"
#include "texpool.h"
#include "font.h"
#include "eventthread.h"
#include "gl-util.h"
#include "global-ibo.h"
#include "quad.h"
#include "binding.h"
#include "exception.h"
#include "sharedmidistate.h"

#include <unistd.h>
#include <stdio.h>
#include <string>
#include <chrono>
#include <SDL_atomic.h>

SharedState *SharedState::instance = 0;
int SharedState::rgssVersion = 0;
static GlobalIBO *_globalIBO = 0;

static const char *gameArchExt()
{
	if (rgssVer == 1)
		return ".rgssad";
	else if (rgssVer == 2)
		return ".rgss2a";
	else if (rgssVer == 3)
		return ".rgss3a";

	assert(!"unreachable");
	return 0;
}

struct SharedStatePrivate
{
	void *bindingData;
	SDL_Window *sdlWindow;
	Scene *screen;

	FileSystem fileSystem;

	EventThread &eThread;
	RGSSThreadData &rtData;
	Config &config;

	SharedMidiState midiState;

	Graphics graphics;
	Input input;
	Audio audio;

	GLState _glState;

	ShaderSet shaders;

	TexPool texPool;

	SharedFontState fontState;
	Font *defaultFont;

	TEX::ID globalTex;
	int globalTexW, globalTexH;
	bool globalTexDirty;

	TEXFBO gpTexFBO;

	TEXFBO atlasTex;

	Quad gpQuad;

	unsigned int stampCounter;
    
    std::chrono::time_point<std::chrono::steady_clock> startupTime;

    /* Runa: the turbo-scaled ("virtual") clock behind SharedState::runTime()
     * (RUNA-542). Essentials v20+ paces movement, animations, messages and
     * waits off System.uptime, which binds straight to runTime() -- so with a
     * real-time clock here, running the engine N times faster produces N times
     * as many Graphics.update calls that each observe ~0 elapsed time and
     * advance nothing. Turbo was a complete no-op on every v20+ game.
     *
     * Integrated rather than computed: vClockAccum holds the virtual seconds
     * elapsed as of vClockSample, and each read adds the real interval since
     * that sample scaled by the multiplier in force. That makes the clock
     * monotonic ACROSS a multiplier change -- the obvious
     * (now - startupTime) * mult would jump backwards the moment turbo is
     * switched off, and System.uptime is used as an absolute timestamp
     * (@wait_start, @_animation_timer_start), so a backwards step strands
     * every pending timer for the length of the jump.
     *
     * At 1.0x this is arithmetically the old expression: it integrates real
     * elapsed time from startup. Accumulated rounding over a 10-hour session
     * is ~4e-8 s, far below the microsecond resolution the old cast had.
     *
     * The spinlock is SDL's because the critical section is three
     * instructions and runTime() is called from the RGSS thread (Ruby,
     * Graphics::update, Bitmap) and from Input's repeat timers; a full mutex
     * would cost more than the work it guards. */
    std::chrono::time_point<std::chrono::steady_clock> vClockSample;
    double vClockAccum;
    SDL_SpinLock vClockLock;

	SharedStatePrivate(RGSSThreadData *threadData)
	    : bindingData(0),
	      sdlWindow(threadData->window),
	      fileSystem(threadData->argv0, threadData->config.allowSymlinks),
	      eThread(*threadData->ethread),
	      rtData(*threadData),
	      config(threadData->config),
	      midiState(threadData->config),
	      graphics(threadData),
	      input(*threadData),
	      audio(*threadData),
	      _glState(threadData->config),
	      fontState(threadData->config),
	      stampCounter(0),
	      /* Runa (RUNA-542): seeded here as well as in init(), because a
	       * default-constructed time_point is the steady_clock epoch -- any
	       * runTime() call landing between construction and init() would
	       * integrate the machine's entire uptime into the accumulator in one
	       * step. init() re-seeds it so the clock still starts at the same
	       * origin as before. */
	      vClockSample(std::chrono::steady_clock::now()),
	      vClockAccum(0.0),
	      vClockLock(0)
	{}
	
	void init(RGSSThreadData *threadData)
	{
        
        startupTime = std::chrono::steady_clock::now();
        vClockSample = startupTime;
        vClockAccum  = 0.0;
        
		/* Shaders have been compiled in ShaderSet's constructor */
		if (gl.ReleaseShaderCompiler)
			gl.ReleaseShaderCompiler();

		std::string archPath = config.execName + gameArchExt();

		for (size_t i = 0; i < config.patches.size(); ++i)
			fileSystem.addPath(config.patches[i].c_str());

		/* Check if a game archive exists */
		FILE *tmp = fopen(archPath.c_str(), "rb");
		if (tmp)
		{
			fileSystem.addPath(archPath.c_str());
			fclose(tmp);
		}

		fileSystem.addPath(".");

		for (size_t i = 0; i < config.rtps.size(); ++i)
			fileSystem.addPath(config.rtps[i].c_str());

		if (config.pathCache)
			fileSystem.createPathCache();

		fileSystem.initFontSets(fontState);

		globalTexW = 128;
		globalTexH = 64;

		globalTex = TEX::gen();
		TEX::bind(globalTex);
		TEX::setRepeat(false);
		TEX::setSmooth(false);
		TEX::allocEmpty(globalTexW, globalTexH);
		globalTexDirty = false;

		TEXFBO::init(gpTexFBO);
		/* Reuse starting values */
		TEXFBO::allocEmpty(gpTexFBO, globalTexW, globalTexH);
		TEXFBO::linkFBO(gpTexFBO);

		/* RGSS3 games will call setup_midi, so there's
		 * no need to do it on startup */
		if (rgssVer <= 2)
			midiState.initIfNeeded(threadData->config);
	}

	~SharedStatePrivate()
	{
		TEX::del(globalTex);
		TEXFBO::fini(gpTexFBO);
		TEXFBO::fini(atlasTex);
	}
};

void SharedState::initInstance(RGSSThreadData *threadData)
{
	/* This section is tricky because of dependencies:
	 * SharedState depends on GlobalIBO existing,
	 * Font depends on SharedState existing */

	rgssVersion = threadData->config.rgssVersion;
    
	_globalIBO = new GlobalIBO();
	_globalIBO->ensureSize(1);

	SharedState::instance = 0;
	Font *defaultFont = 0;

	try
	{
		SharedState::instance = new SharedState(threadData);
		Font::initDefaults(instance->p->fontState);
		defaultFont = new Font();
	}
	catch (const Exception &exc)
	{
		delete _globalIBO;
		delete SharedState::instance;
		delete defaultFont;

		throw exc;
	}

	SharedState::instance->p->defaultFont = defaultFont;
}

void SharedState::finiInstance()
{
	delete SharedState::instance->p->defaultFont;

	delete SharedState::instance;

	delete _globalIBO;
}

void SharedState::setScreen(Scene &screen)
{
	p->screen = &screen;
}

#define GSATT(type, lower) \
	type SharedState :: lower() const \
	{ \
		return p->lower; \
	}

GSATT(void*, bindingData)
GSATT(SDL_Window*, sdlWindow)
GSATT(Scene*, screen)
GSATT(FileSystem&, fileSystem)
GSATT(EventThread&, eThread)
GSATT(RGSSThreadData&, rtData)
GSATT(Config&, config)
GSATT(Graphics&, graphics)
GSATT(Input&, input)
GSATT(Audio&, audio)
GSATT(GLState&, _glState)
GSATT(ShaderSet&, shaders)
GSATT(TexPool&, texPool)
GSATT(Quad&, gpQuad)
GSATT(SharedFontState&, fontState)
GSATT(SharedMidiState&, midiState)

void SharedState::setBindingData(void *data)
{
	p->bindingData = data;
}

void SharedState::ensureQuadIBO(size_t minSize)
{
	_globalIBO->ensureSize(minSize);
}

GlobalIBO &SharedState::globalIBO()
{
	return *_globalIBO;
}

void SharedState::bindTex()
{
	TEX::bind(p->globalTex);

	if (p->globalTexDirty)
	{
		TEX::allocEmpty(p->globalTexW, p->globalTexH);
		p->globalTexDirty = false;
	}
}

void SharedState::ensureTexSize(int minW, int minH, Vec2i &currentSizeOut)
{
	if (minW > p->globalTexW)
	{
		p->globalTexDirty = true;
		p->globalTexW = findNextPow2(minW);
	}

	if (minH > p->globalTexH)
	{
		p->globalTexDirty = true;
		p->globalTexH = findNextPow2(minH);
	}

	currentSizeOut = Vec2i(p->globalTexW, p->globalTexH);
}

TEXFBO &SharedState::gpTexFBO(int minW, int minH)
{
	bool needResize = false;

	if (minW > p->gpTexFBO.width)
	{
		p->gpTexFBO.width = findNextPow2(minW);
		needResize = true;
	}

	if (minH > p->gpTexFBO.height)
	{
		p->gpTexFBO.height = findNextPow2(minH);
		needResize = true;
	}

	if (needResize)
	{
		TEX::bind(p->gpTexFBO.tex);
		TEX::allocEmpty(p->gpTexFBO.width, p->gpTexFBO.height);
	}

	return p->gpTexFBO;
}

void SharedState::requestAtlasTex(int w, int h, TEXFBO &out)
{
	TEXFBO tex;

	if (w == p->atlasTex.width && h == p->atlasTex.height)
	{
		tex = p->atlasTex;
		p->atlasTex = TEXFBO();
	}
	else
	{
		TEXFBO::init(tex);
		TEXFBO::allocEmpty(tex, w, h);
		TEXFBO::linkFBO(tex);
	}

	out = tex;
}

void SharedState::releaseAtlasTex(TEXFBO &tex)
{
	/* No point in caching an invalid object */
	if (tex.tex == TEX::ID(0))
		return;

	TEXFBO::fini(p->atlasTex);

	p->atlasTex = tex;
}

void SharedState::checkShutdown()
{
	if (!p->rtData.rqTerm)
		return;

	p->rtData.rqTermAck.set();
	p->texPool.disable();
	scriptBinding->terminate();
}

void SharedState::checkReset()
{
	if (!p->rtData.rqReset)
		return;

	p->rtData.rqReset.clear();
	scriptBinding->reset();
}

Font &SharedState::defaultFont() const
{
	return *p->defaultFont;
}

double SharedState::runTime() {
    if (!p) return 0;

    /* Runa (RUNA-542): read the turbo multiplier the UI last stored rather
     * than Graphics' applied copy -- the two differ for at most one frame and
     * this must stay callable with no Graphics frame in flight. The `!(>= 1)`
     * spelling also rejects a NaN, which would otherwise poison the
     * accumulator permanently. */
    double mult = runa_speed_multiplier.load(std::memory_order_relaxed);
    if (!(mult >= 1.0))
        mult = 1.0;

    const auto now = std::chrono::steady_clock::now();

    SDL_AtomicLock(&p->vClockLock);

    const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
                           now - p->vClockSample).count();

    /* Advance the sample point by exactly the microseconds consumed, NEVER to
     * `now`: the cast truncates, and assigning `now` would drop the leftover
     * sub-microsecond remainder on every call. That is a real drift, not a
     * rounding nicety -- runTime() is called several times per frame, so at
     * ~600 calls/s an average half-microsecond loss each is ~0.03% slow, and
     * it is one-directional. Carrying the remainder makes the clock exactly
     * the old (now - startupTime) expression at 1.0x, which is the property
     * that keeps this change confined to turbo.
     *
     * The `us > 0` guard then only skips the no-op case (two calls inside the
     * same microsecond), where there is nothing to add and nothing to carry. */
    if (us > 0) {
        p->vClockAccum += ((double)us / 1000000.0) * mult;
        p->vClockSample += std::chrono::microseconds(us);
    }

    const double out = p->vClockAccum;

    SDL_AtomicUnlock(&p->vClockLock);

    return out;
}

double SharedState::realTime() {
    if (!p) return 0;
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(now - p->startupTime).count() / 1000.0 / 1000.0;
}

unsigned int SharedState::genTimeStamp()
{
	return p->stampCounter++;
}

SharedState::SharedState(RGSSThreadData *threadData)
{
	p = new SharedStatePrivate(threadData);
	SharedState::instance = this;
	try
	{
		p->init(threadData);
		p->screen = p->graphics.getScreen();
	}
	catch (const Exception &exc)
	{
		// If the "error" was the user quitting the game before the path cache finished building,
		// then just return
		if (rtData().rqTerm)
			return;
		
		delete p;
		SharedState::instance = 0;
		
		throw exc;
	}
}

SharedState::~SharedState()
{
	delete p;
}
