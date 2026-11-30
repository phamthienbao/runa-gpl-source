/*
 ** graphics.cpp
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

#include "graphics.h"

#include <cstdio>

/* Runa: patch #24 -- temporary debug switches for one game's
 * post-battle freeze root-cause isolation. All default off (0); toggled
 * at runtime by Runa's own bridge (mkxpz_bridge.mm) from a plain-text
 * config file the user edits between test runs, no rebuild needed per
 * switch. runa_dbg_log() is implemented in Runner's mkxpz_bridge.mm, not
 * in this engine. See build-mkxpz.sh patch #24 for the full reasoning.
 * TEMPORARY -- remove once the freeze investigation concludes. */
extern "C" {
    int runa_dbg_switch_a = 0; /* disable all rendering (redrawScreen) */
    int runa_dbg_switch_e = 0; /* bypass the rqWindowAdjust busy-spin */
    void runa_dbg_log(const char *msg);
}

#include "alstream.h"
#include "audio.h"
#include "binding.h"
#include "bitmap.h"
#include "config.h"
#include "debugwriter.h"
#include "disposable.h"
#include "etc.h"
#include "etc-internal.h"
#include "eventthread.h"
#include "filesystem.h"
#include "gl-fun.h"
#include "gl-util.h"
#include "glstate.h"
#include "intrulist.h"
#include "quad.h"
#include "scene.h"
#include "shader.h"
#include "sharedstate.h"
#include "texpool.h"
#include "theoraplay/theoraplay.h"
#include "util.h"
#include "input.h"
#include "sprite.h"

#include <SDL.h>
#include <SDL_image.h>
#include <SDL_timer.h>
#include <SDL_video.h>
#include <SDL_mutex.h>
#include <SDL_thread.h>

#ifdef MKXPZ_STEAM
#include "steamshim_child.h"
#endif

#include <algorithm>
#include <errno.h>
#include <sys/time.h>
#include <unistd.h>
#include <time.h>
#include <cmath>
#include <climits>


/* Runa: engine-level turbo / fast-forward (RUNA-360). Declared in graphics.h;
 * written by mkxpz_set_speed_multiplier() from the UI thread, consumed by
 * Graphics::update() on the RGSS thread. */
std::atomic<double> runa_speed_multiplier{1.0};

/* Runa: battery saver render divisor (RUNA-557). See graphics.h. */
std::atomic<int> runa_render_divisor{1};

#define DEF_SCREEN_W (rgssVer == 1 ? 640 : 544)
#define DEF_SCREEN_H (rgssVer == 1 ? 480 : 416)

#define DEF_FRAMERATE (rgssVer == 1 ? 40 : 60)

/* Runa (RUNA-542): hard floor on how long the turbo frame-skip path may go
 * without presenting a frame, in real milliseconds. 33 == a 30 fps display
 * floor. See the skip block in Graphics::update() for why this is a time
 * budget and not a skip count. */
#define RUNA_MAX_SKIP_INTERVAL_MS 33

#define DEF_MAX_VIDEO_FRAMES 30
#define VIDEO_DELAY 10
#define MOVIE_AUDIO_BUFFER_SIZE 2048
#define AUDIO_BUFFER_LEN_MS 2000

typedef struct AudioQueue
{
    const THEORAPLAY_AudioPacket *audio;
    int offset;
    struct AudioQueue *next;
} AudioQueue;


static long readMovie(THEORAPLAY_Io *io, void *buf, long buflen)
{
    SDL_RWops *f = (SDL_RWops *) io->userdata;
    return (long) SDL_RWread(f, buf, 1, buflen);
} // IoFopenRead


static void closeMovie(THEORAPLAY_Io *io)
{
    SDL_RWops *f = (SDL_RWops *) io->userdata;
    SDL_RWclose(f);
    free(io);
} // IoFopenClose


struct Movie
{
    THEORAPLAY_Decoder *decoder;
    const THEORAPLAY_AudioPacket *audio;
    const THEORAPLAY_VideoFrame *video;
    bool hasVideo;
    bool hasAudio;
    bool skippable;
    Bitmap *videoBitmap;
    SDL_RWops srcOps;
    SDL_Thread *audioThread;
    AtomicFlag audioThreadTermReq;
    volatile AudioQueue *audioQueueHead;
    volatile AudioQueue *audioQueueTail;
    ALuint audioSource;
    ALuint alBuffers[STREAM_BUFS];
    ALshort audioBuffer[MOVIE_AUDIO_BUFFER_SIZE];
    SDL_mutex *audioMutex;
    /* Runa patch #76 (RUNA-697): true once startAudio() has made the AL
     * objects, the mutex and the audio thread. */
    bool audioStarted;

    /* Runa patch #76 (RUNA-697): hasVideo/hasAudio, the audio queue and the
     * mutex were left uninitialised, and ~Movie reads all of them even when
     * preparePlayback() failed before setting them. */
    Movie(bool skippable_)
    : decoder(0), audio(0), video(0), hasVideo(false), hasAudio(false),
      skippable(skippable_), videoBitmap(0), audioThread(0),
      audioQueueHead(0), audioQueueTail(0), audioSource(0), audioMutex(0),
      audioStarted(false)
    {
    }
    bool preparePlayback()
    {
        
        // https://theora.org/doc/libtheora-1.0/codec_8h.html
        // https://ffmpeg.org/doxygen/0.11/group__lavc__misc__pixfmt.html
        THEORAPLAY_Io *io = (THEORAPLAY_Io *) malloc(sizeof (THEORAPLAY_Io));
        if(!io) {
            SDL_RWclose(&srcOps);
            return false;
        }
        
        io->read = readMovie;
        io->close = closeMovie;
        io->userdata = &srcOps;
        decoder = THEORAPLAY_startDecode(io, DEF_MAX_VIDEO_FRAMES, THEORAPLAY_VIDFMT_RGBA);
        if (!decoder) {
            SDL_RWclose(&srcOps);
            return false;
        }
        
        // Wait until the decoder has parsed out some basic truths from the file.
        while (!THEORAPLAY_isInitialized(decoder)) {
            SDL_Delay(VIDEO_DELAY);
        }
        
        // Once we're initialized, we can tell if this file has audio and/or video.
        hasAudio = THEORAPLAY_hasAudioStream(decoder);
        hasVideo = THEORAPLAY_hasVideoStream(decoder);
        
        // Queue up the audio
        if (hasAudio) {
            while ((audio = THEORAPLAY_getAudio(decoder)) == NULL) {
                if ((THEORAPLAY_availableVideo(decoder) >= DEF_MAX_VIDEO_FRAMES)) {
                    break;  // we'll never progress, there's no audio yet but we've prebuffered as much as we plan to.
                }
                SDL_Delay(VIDEO_DELAY);
            }
        }
        
        // No video, so no point in doing anything else
        if (!hasVideo) {
            /* Runa patch #76 (RUNA-697): ~Movie stops the decoder too, so
             * this freed it twice (an audio-only .ogv). Let ~Movie do it. */
            return false;
        }
        
        // Wait until we have video
        while ((video = THEORAPLAY_getVideo(decoder)) == NULL) {
            SDL_Delay(VIDEO_DELAY);
        }
        
        // Wait until we have audio, if applicable
        /* Runa patch #76 (RUNA-697): this packet was dropped by overwriting
         * the pointer, i.e. leaked. Still dropped, now freed. */
        if (audio) THEORAPLAY_freeAudio(audio);
        audio = NULL;
        if (hasAudio) {
            while ((audio = THEORAPLAY_getAudio(decoder)) == NULL && THEORAPLAY_availableVideo(decoder) < DEF_MAX_VIDEO_FRAMES) {
                SDL_Delay(VIDEO_DELAY);
            }
        }
        // Create this Bitmap without a hires replacement, because we don't
        // support hires replacement for Movies yet.
        videoBitmap = new Bitmap(video->width, video->height, true);
        audioQueueHead = NULL;
        audioQueueTail = NULL;
        
        return true;
    }
    
    void queueAudioPacket(const THEORAPLAY_AudioPacket *audio) {
        AudioQueue *item = NULL;
        
        if (!audio) {
            return;
        }
        
        item = (AudioQueue *) malloc(sizeof (AudioQueue));
        if (!item) {
            THEORAPLAY_freeAudio(audio);
            return;  // oh well.
        }
        
        item->audio = audio;
        item->offset = 0;
        item->next = NULL;
        
        SDL_LockMutex(audioMutex);
        if (audioQueueTail) {
            audioQueueTail->next = item;
        } else {
            audioQueueHead = item;
        }
        audioQueueTail = item;
        SDL_UnlockMutex(audioMutex);
    }
    
    void bufferMovieAudio(THEORAPLAY_Decoder *decoder, const Uint32 now) {
        const THEORAPLAY_AudioPacket *audio;
        while ((audio = THEORAPLAY_getAudio(decoder)) != NULL) {
            /* Runa patch #76 (RUNA-697): read before queueing -- the queue
             * frees the packet when its node cannot be allocated. */
            const unsigned int playms = audio->playms;
            queueAudioPacket(audio);
            if (playms >= now + AUDIO_BUFFER_LEN_MS) {  // don't let this get too far ahead.
                break;
            }
        }
    }

    void streamMovieAudio(){
        ALint state = 0;
        ALint procBufs = STREAM_BUFS;	    
        volatile AudioQueue *audioPacketAndOffset;
        /* Runa patch #76 (RUNA-697): were read uninitialised when the first
         * pass found no packet; every real packet overwrites them. */
        int channels = 2;
        int sampleRate = 44100;
        float *sourceSamples;
        ALuint samplesToProcess;
        ALshort *sampleBuffer;
        ALuint remainingSamples;

        while(true) {
            while(procBufs--) {
                // Quit if audio thread terminate request has been made
                if (audioThreadTermReq) return;

                remainingSamples = MOVIE_AUDIO_BUFFER_SIZE;
                sampleBuffer = audioBuffer;
                SDL_LockMutex(audioMutex);

                while(audioQueueHead && (remainingSamples > 0)) {
                    audioPacketAndOffset = audioQueueHead;
                    channels = audioPacketAndOffset->audio->channels;
                    sampleRate = audioPacketAndOffset->audio->freq;
                    sourceSamples = audioPacketAndOffset->audio->samples + (audioPacketAndOffset->offset * channels);
                    samplesToProcess = (audioPacketAndOffset->audio->frames - audioPacketAndOffset->offset) * channels;

                    if (samplesToProcess > remainingSamples) samplesToProcess = remainingSamples;

                    for (ALuint i = 0; i < samplesToProcess; i++) {
                        const float val = (*(sourceSamples++));
                        if (val < -1.0f) {
                            *(sampleBuffer++) = SHRT_MIN;
                        } else if (val > 1.0f) {
                            *(sampleBuffer++) = SHRT_MAX;
                        } else {
                            *(sampleBuffer++) = (ALshort) (val * SHRT_MAX);
                        }
                    }

                    // Necessary to remember position between repeated iterations
                    audioPacketAndOffset->offset += (samplesToProcess / channels);
                    remainingSamples -= samplesToProcess;

                    // The current audio packet has been completed
                    if ((audioPacketAndOffset->offset) >= audioPacketAndOffset->audio->frames) {
                        audioQueueHead = audioPacketAndOffset->next;
                        THEORAPLAY_freeAudio(audioPacketAndOffset->audio);
                        free((void *) audioPacketAndOffset);
                    }
                }

                if(!audioQueueHead) audioQueueTail = NULL;

                SDL_UnlockMutex(audioMutex);

                alBufferData(alBuffers[procBufs], channels == 1 ? AL_FORMAT_MONO16 : AL_FORMAT_STEREO16, audioBuffer,
                    (MOVIE_AUDIO_BUFFER_SIZE - remainingSamples) * sizeof(ALshort), sampleRate);
                alSourceQueueBuffers(audioSource, 1, &alBuffers[procBufs]);     
                alGetSourcei(audioSource, AL_SOURCE_STATE, &state);
                if(state != AL_PLAYING) alSourcePlay(audioSource);
            }

            // Periodically check the buffers until one is available
            while(true) {
                // Quit if audio thread terminate request has been made
                if (audioThreadTermReq) return;

                alGetSourcei(audioSource, AL_BUFFERS_PROCESSED, &procBufs);
                if(procBufs > 0) break;
                SDL_Delay(AUDIO_SLEEP);
            }
            alSourceUnqueueBuffers(audioSource, procBufs, alBuffers);
        }
    }
    
    bool startAudio(float volume)
    {
        alGenSources(1, &audioSource);
        alGenBuffers(STREAM_BUFS, alBuffers);
        alSourcef(audioSource, AL_GAIN, volume);

        audioThreadTermReq.clear();
        audioMutex = SDL_CreateMutex();
        queueAudioPacket(audio);
        audio = NULL;
        bufferMovieAudio(decoder, 0);
        audioThread = createSDLThread <Movie, &Movie::streamMovieAudio>(this, "movieaudio");
        audioStarted = true;

        return true;
    }
    
    void play(float volume)
    {
        Uint32 frameMs = 0;
        Uint32 baseTicks = SDL_GetTicks();
        bool openedAudio = false;
        while (THEORAPLAY_isDecoding(decoder)) {
            // Check for reset/shutdown input
            if(shState->graphics().updateMovieInput(this)) break;
            
            // Check for attempted skip
            if (skippable) {
                shState->input().update();
                if  (shState->input().isTriggered(Input::C) || shState->input().isTriggered(Input::B)) break;
            }
            
            const Uint32 now = SDL_GetTicks() - baseTicks;
            
            if (!video) {
                video = THEORAPLAY_getVideo(decoder);
            }
            
            if (hasAudio) {
                if (!audio) {
                    audio = THEORAPLAY_getAudio(decoder);
                }
                
                if (audio && !openedAudio) {
                    if(!startAudio(volume)){
                        Debug() << "Error opening movie audio!";
                        break;
                    }
                    openedAudio = true;
                }
                
            }
            
            if (video && (video->playms <= now)) {
                frameMs = (video->fps == 0.0) ? 0 : ((Uint32) (1000.0 / video->fps));
                if ( frameMs && ((now - video->playms) >= frameMs) )
                {
                    // Skip frames to catch up
                    const THEORAPLAY_VideoFrame *last = video;
                    while ((video = THEORAPLAY_getVideo(decoder)) != NULL)
                    {
                        THEORAPLAY_freeVideo(last);
                        last = video;
                        if ((now - video->playms) < frameMs)
                            break;
                    } 

                    if (!video)
                        video = last;
                }

                // Application is too far behind
                if (!video) {
                    Debug() << "WARNING: Video playback cannot keep up!";
                    break;
                }

                // Got a video frame, now draw it
                videoBitmap->replaceRaw(video->pixels, video->width * video->height * 4);
                shState->graphics().update(false);
                THEORAPLAY_freeVideo(video);
                video = NULL;

            } else {
                // Next video frame not yet ready, let the CPU breathe
                SDL_Delay(VIDEO_DELAY);
            }
            
            if (openedAudio) {
                bufferMovieAudio(decoder, now);
            }
        }
    }
    
    /* Runa patch #76 (RUNA-697): upstream freed the head and tail packets and
     * destroyed the mutex BEFORE stopping the audio thread, which was still
     * reading and freeing those same packets. A movie ended or skipped
     * mid-audio could therefore free a packet twice and corrupt the heap;
     * the 1.4.3 crash reports abort in theoraplay's worker on an audio-list
     * assert. Stop the thread first, then free the whole queue (the middle
     * nodes leaked before), then the mutex. Playback itself is unchanged. */
    ~Movie()
    {
        if (audioStarted) {
            audioThreadTermReq.set();
            if(audioThread) {
                SDL_WaitThread(audioThread, 0);
                audioThread = 0;
            }

            volatile AudioQueue *node = audioQueueHead;
            while (node) {
                volatile AudioQueue *next = node->next;
                THEORAPLAY_freeAudio(node->audio);
                free((void *) node);
                node = next;
            }
            audioQueueHead = NULL;
            audioQueueTail = NULL;

            SDL_DestroyMutex(audioMutex);
            audioMutex = 0;
            alSourceStop(audioSource);
            alDeleteSources(1, &audioSource);
            alDeleteBuffers(STREAM_BUFS, alBuffers);
        }
        if (video) THEORAPLAY_freeVideo(video);
        if (audio) THEORAPLAY_freeAudio(audio);
        if (decoder) THEORAPLAY_stopDecode(decoder);
        delete videoBitmap;
    }
};

struct MovieOpenHandler : FileSystem::OpenHandler
{
    SDL_RWops *srcOps;
    
    MovieOpenHandler(SDL_RWops &srcOps)
    :   srcOps(&srcOps)
    {}
    
    bool tryRead(SDL_RWops &ops, const char *ext)
    {
        *srcOps = ops;
        return true;
    }
};

struct PingPong {
    TEXFBO rt[2];
    uint8_t srcInd, dstInd;
    int screenW, screenH;
    
    PingPong(int screenW, int screenH)
    : srcInd(0), dstInd(1), screenW(screenW), screenH(screenH) {
        for (int i = 0; i < 2; ++i) {
            TEXFBO::init(rt[i]);
            TEXFBO::allocEmpty(rt[i], screenW, screenH);
            TEXFBO::linkFBO(rt[i]);
            gl.ClearColor(0, 0, 0, 1);
            FBO::clear();
        }
    }
    
    ~PingPong() {
        for (int i = 0; i < 2; ++i)
            TEXFBO::fini(rt[i]);
    }
    
    TEXFBO &backBuffer() { return rt[srcInd]; }
    
    TEXFBO &frontBuffer() { return rt[dstInd]; }
    
    /* Better not call this during render cycles */
    void resize(int width, int height) {
        screenW = width;
        screenH = height;
        
        for (int i = 0; i < 2; ++i)
            TEXFBO::allocEmpty(rt[i], width, height);
    }
    
    void startRender() { bind(); }
    
    void swapRender() {
        std::swap(srcInd, dstInd);
        
        bind();
    }
    
    void clearBuffers() {
        glState.clearColor.pushSet(Vec4(0, 0, 0, 1));
        
        for (int i = 0; i < 2; ++i) {
            FBO::bind(rt[i].fbo);
            FBO::clear();
        }
        
        glState.clearColor.pop();
    }
    
private:
    void bind() { FBO::bind(rt[dstInd].fbo); }
};

class ScreenScene : public Scene {
public:
    ScreenScene(int width, int height) : pp(width, height) {
        updateReso(width, height);
        
        brightEffect = false;
        brightnessQuad.setColor(Vec4());
    }
    
    void composite() {
        const int w = geometry.rect.w;
        const int h = geometry.rect.h;
        
        shState->prepareDraw();
        
        pp.startRender();
        
        glState.viewport.set(IntRect(0, 0, w, h));
        
        FBO::clear();
        
        Scene::composite();
        
        if (brightEffect) {
            SimpleColorShader &shader = shState->shaders().simpleColor;
            shader.bind();
            shader.applyViewportProj();
            shader.setTranslation(Vec2i());
            
            brightnessQuad.draw();
        }
    }
    
    void requestViewportRender(const Vec4 &c, const Vec4 &f, const Vec4 &t) {
        const IntRect &viewpRect = glState.scissorBox.get();
        const IntRect &screenRect = geometry.rect;
        
        const bool toneRGBEffect = t.xyzNotNull();
        const bool toneGrayEffect = t.w != 0;
        const bool colorEffect = c.w > 0;
        const bool flashEffect = f.w > 0;
        
        if (toneGrayEffect) {
            pp.swapRender();
            
            if (!viewpRect.encloses(screenRect)) {
                /* Scissor test _does_ affect FBO blit operations,
                 * and since we're inside the draw cycle, it will
                 * be turned on, so turn it off temporarily */
                glState.scissorTest.pushSet(false);
                
                int scaleIsSpecial = GLMeta::blitScaleIsSpecial(pp.frontBuffer(), false, geometry.rect, pp.backBuffer(), geometry.rect);

                GLMeta::blitBegin(pp.frontBuffer(), false, scaleIsSpecial);
                GLMeta::blitSource(pp.backBuffer(), scaleIsSpecial);
                GLMeta::blitRectangle(geometry.rect, Vec2i());
                GLMeta::blitEnd();
                
                glState.scissorTest.pop();
            }
            
            GrayShader &shader = shState->shaders().gray;
            shader.bind();
            shader.setGray(t.w);
            shader.applyViewportProj();
            shader.setTexSize(screenRect.size());
            
            TEX::bind(pp.backBuffer().tex);
            
            glState.blend.pushSet(false);
            screenQuad.draw();
            glState.blend.pop();
        }
        
        if (!toneRGBEffect && !colorEffect && !flashEffect)
            return;
        
        FlatColorShader &shader = shState->shaders().flatColor;
        shader.bind();
        shader.applyViewportProj();
        
        if (toneRGBEffect) {
            /* First split up additive / substractive components */
            Vec4 add, sub;
            
            if (t.x > 0)
                add.x = t.x;
            if (t.y > 0)
                add.y = t.y;
            if (t.z > 0)
                add.z = t.z;
            
            if (t.x < 0)
                sub.x = -t.x;
            if (t.y < 0)
                sub.y = -t.y;
            if (t.z < 0)
                sub.z = -t.z;
            
            /* Then apply them using hardware blending */
            gl.BlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
            
            if (add.xyzNotNull()) {
                gl.BlendEquation(GL_FUNC_ADD);
                shader.setColor(add);
                
                screenQuad.draw();
            }
            
            if (sub.xyzNotNull()) {
                gl.BlendEquation(GL_FUNC_REVERSE_SUBTRACT);
                shader.setColor(sub);
                
                screenQuad.draw();
            }
        }
        
        if (colorEffect || flashEffect) {
            gl.BlendEquation(GL_FUNC_ADD);
            gl.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO,
                                 GL_ONE);
        }
        
        if (colorEffect) {
            shader.setColor(c);
            screenQuad.draw();
        }
        
        if (flashEffect) {
            shader.setColor(f);
            screenQuad.draw();
        }
        
        glState.blendMode.refresh();
    }
    
    void setBrightness(float norm) {
        brightnessQuad.setColor(Vec4(0, 0, 0, 1.0f - norm));
        
        brightEffect = norm < 1.0f;
    }
    
    void updateReso(int width, int height) {
        geometry.rect.w = width;
        geometry.rect.h = height;
        
        screenQuad.setTexPosRect(geometry.rect, geometry.rect);
        brightnessQuad.setTexPosRect(geometry.rect, geometry.rect);
        
        notifyGeometryChange();
    }
    
    void setResolution(int width, int height) {
        pp.resize(width, height);
        updateReso(width, height);
    }
    
    PingPong &getPP() { return pp; }
    
private:
    PingPong pp;
    Quad screenQuad;
    
    Quad brightnessQuad;
    bool brightEffect;
};

/* Nanoseconds per second */
#define NS_PER_S 1000000000

struct FPSLimiter {
    uint64_t lastTickCount;
    
    /* ticks per frame */
    int64_t tpf;
    
    /* Ticks per second */
    const uint64_t tickFreq;
    
    /* Ticks per milisecond */
    const uint64_t tickFreqMS;
    
    /* Ticks per nanosecond */
    const double tickFreqNS;
    
    bool disabled;
    
    /* Data for frame timing adjustment */
    struct {
        /* Last tick count */
        uint64_t last;
        
        /* How far behind/in front we are for ideal frame timing */
        int64_t idealDiff;
        
        bool resetFlag;
    } adj;
    
    FPSLimiter(uint16_t desiredFPS)
    : lastTickCount(SDL_GetPerformanceCounter()),
    tickFreq(SDL_GetPerformanceFrequency()), tickFreqMS(tickFreq / 1000),
    tickFreqNS((double)tickFreq / NS_PER_S), disabled(false) {
        setDesiredFPS(desiredFPS);
        
        adj.last = SDL_GetPerformanceCounter();
        adj.idealDiff = 0;
        adj.resetFlag = false;
    }
    
    void setDesiredFPS(uint16_t value) { tpf = tickFreq / value; }
    
    void delay() {
        if (disabled)
            return;
        
        int64_t tickDelta = SDL_GetPerformanceCounter() - lastTickCount;
        int64_t toDelay = tpf - tickDelta;
        
        /* Compensate for the last delta
         * to the ideal timestep */
        toDelay -= adj.idealDiff;
        
        if (toDelay < 0)
            toDelay = 0;
        
        delayTicks(toDelay);
        
        uint64_t now = lastTickCount = SDL_GetPerformanceCounter();
        int64_t diff = now - adj.last;
        adj.last = now;
        
        /* Recalculate our temporal position
         * relative to the ideal timestep */
        adj.idealDiff = diff - tpf + adj.idealDiff;
        
        if (adj.resetFlag) {
            adj.idealDiff = 0;
            adj.resetFlag = false;
        }
    }
    
    void resetFrameAdjust() { adj.resetFlag = true; }
    
    /* If we're more than a full frame's worth
     * of ticks behind the ideal timestep,
     * there's no choice but to skip frame(s)
     * to catch up */
    bool frameSkipRequired() const {
        if (disabled)
            return false;
        
        return adj.idealDiff > tpf;
    }
    
private:
    void delayTicks(uint64_t ticks) {
#if defined(HAVE_NANOSLEEP)
        struct timespec req;
        uint64_t nsec = ticks / tickFreqNS;
        req.tv_sec = nsec / NS_PER_S;
        req.tv_nsec = nsec % NS_PER_S;
        errno = 0;
        
        while (nanosleep(&req, &req) == -1) {
            int err = errno;
            errno = 0;
            
            if (err == EINTR)
                continue;
            
            Debug() << "nanosleep failed. errno:" << err;
            SDL_Delay(ticks / tickFreqMS);
            break;
        }
#else
        SDL_Delay(ticks / tickFreqMS);
#endif
    }
};

struct GraphicsPrivate {
    /* Screen resolution, ie. the resolution at which
     * RGSS renders at (settable with Graphics.resize_screen).
     * Can only be changed from within RGSS */
    Vec2i scRes;
    Vec2i scResLores;
    
    /* Screen size, to which the rendered frames are scaled up.
     * This can be smaller than the window size when fixed aspect
     * ratio is enforced */
    Vec2i scSize;
    
    /* Actual physical size of the game window */
    Vec2i winSize;
    
    /* Offset in the game window at which the scaled game screen
     * is blitted inside the game window */
    Vec2i scOffset;
    
    // Scaling factor, used to display the screen properly
    // on Retina displays
    int scalingFactor;
    
    ScreenScene screen;
    RGSSThreadData *threadData;
    SDL_GLContext glCtx;
    
    int frameRate;
    int frameCount;
    int brightness;
    
    double last_update;
    
    
    FPSLimiter fpsLimiter;
    
    // Can be set from Ruby. Takes priority over config setting.
    bool useFrameSkip;
    
    /* Runa (RUNA-542): SDL_GetTicks() at the last PRESENTED frame, i.e. the
     * base of the skip path's real-time budget. Uint32 like SDL's own
     * counter, so the 49-day wrap subtracts correctly. */
    Uint32 lastRenderTicks;

    /* Runa (RUNA-542): the display refresh rate captured at construction when
     * config.syncToRefreshrate is set, or 0. Held separately from frameRate
     * because under that config mkxp-z deliberately ignores the game's
     * Graphics.frame_rate= and paces off the display -- so the game is free
     * to write frameRate to something unrelated, and turbo must still raise
     * the rate the engine is actually being paced at. */
    int syncBaseRate;

    /* Runa: the turbo multiplier currently reflected in fpsLimiter (RUNA-360).
     * Graphics::update() compares this against the runa_speed_multiplier
     * global each frame and re-applies the limit only when they diverge, so
     * the steady-state cost of the feature is one relaxed atomic load per
     * frame. */
    double appliedSpeedMult;
    /* Runa (RUNA-557): last render divisor applied, mirroring
     * appliedSpeedMult -- see the pickup in Graphics::update(). */
    int appliedRenderDivisor;
    
    bool frozen;
    TEXFBO frozenScene;
    Quad screenQuad;
    
    float backingScaleFactor;
    
    Vec2i integerScaleFactor;
    TEXFBO integerScaleBuffer;
    bool integerScaleActive;
    bool integerLastMileScaling;
    
    std::vector<double> avgFPSData;
    double last_avg_update;
    SDL_mutex *avgFPSLock;
    
    SDL_mutex *glResourceLock;
    bool multithreadedMode;
    
    /* Global list of all live Disposables
     * (disposed on reset) */
    IntruList<Disposable> dispList;
    
    GraphicsPrivate(RGSSThreadData *rtData)
    : scResLores(DEF_SCREEN_W, DEF_SCREEN_H),
    scRes(rtData->config.enableHires ? (int)lround(rtData->config.framebufferScalingFactor * DEF_SCREEN_W) : DEF_SCREEN_W,
        rtData->config.enableHires ? (int)lround(rtData->config.framebufferScalingFactor * DEF_SCREEN_H) : DEF_SCREEN_H),
    scSize(scRes),
    winSize(rtData->config.defScreenW, rtData->config.defScreenH),
    screen(scRes.x, scRes.y), threadData(rtData),
    glCtx(SDL_GL_GetCurrentContext()), multithreadedMode(true),
    frameRate(DEF_FRAMERATE), frameCount(0), brightness(255),
    fpsLimiter(frameRate), useFrameSkip(rtData->config.frameSkip),
    lastRenderTicks(SDL_GetTicks()), syncBaseRate(0),
    appliedSpeedMult(1.0), appliedRenderDivisor(1), frozen(false),
    last_update(0), last_avg_update(0), backingScaleFactor(1), integerScaleFactor(0, 0),
    integerScaleActive(rtData->config.integerScaling.active),
    integerLastMileScaling(rtData->config.integerScaling.lastMileScaling) {
        avgFPSData = std::vector<double>();
        avgFPSLock = SDL_CreateMutex();
        glResourceLock = SDL_CreateMutex();
        
        if (integerScaleActive) {
            integerScaleFactor = Vec2i(0, 0);
            /* Runa: findHighestIntegerScale() must run before the initial
             * recalculateScreenSize() below, exactly as setIntegerScaling()
             * already does further down in this file -- otherwise
             * integerScaleFactor stays (0, 0) through construction, making
             * scSize collapse to zero and integerScaleStepApplicable() (which
             * requires factor >= 1) reject the integer-scale render path
             * until some later event happens to repost windowSizeMsg and
             * trigger checkResize(). See RUNA-356 pixel-perfect investigation. */
            findHighestIntegerScale();
            rebuildIntegerScaleBuffer();
        }

        recalculateScreenSize(rtData->config.fixedAspectRatio);
        updateScreenResoRatio(rtData);
        
        TEXFBO::init(frozenScene);
        TEXFBO::allocEmpty(frozenScene, scRes.x, scRes.y);
        TEXFBO::linkFBO(frozenScene);
        
        FloatRect screenRect(0, 0, scRes.x, scRes.y);
        screenQuad.setTexPosRect(screenRect, screenRect);
        
        fpsLimiter.resetFrameAdjust();
    }
    
    ~GraphicsPrivate() {
        TEXFBO::fini(frozenScene);
        TEXFBO::fini(integerScaleBuffer);
        SDL_DestroyMutex(avgFPSLock);
        SDL_DestroyMutex(glResourceLock);
    }
    
    void updateScreenResoRatio(RGSSThreadData *rtData) {
        Vec2 &ratio = rtData->sizeResoRatio;
        ratio.x = (float)scRes.x / scSize.x * backingScaleFactor;
        ratio.y = (float)scRes.y / scSize.y * backingScaleFactor;
        
        rtData->screenOffset = scOffset / backingScaleFactor;
    }
    
    /* Enforces fixed aspect ratio, if desired */
    void recalculateScreenSize(bool fixedAspectRatio) {
        scSize = winSize;
        
        if (!fixedAspectRatio) {
            if (!integerScaleActive || (integerScaleActive && integerLastMileScaling)) {
                scOffset = Vec2i(0, 0);
                return;
            }
        }
        
        if (integerScaleActive && !integerLastMileScaling) {
            scOffset.x = ((winSize.x / 2) - (scRes.x / 2) * integerScaleFactor.x);
            scOffset.y = ((winSize.y / 2) - (scRes.y / 2) * integerScaleFactor.y);
            
            scSize = Vec2i(scRes.x * integerScaleFactor.x, scRes.y * integerScaleFactor.y);
            return;
        }
        
        float resRatio = (float)scRes.x / scRes.y;
        float winRatio = (float)winSize.x / winSize.y;
        
        if (resRatio > winRatio)
            scSize.y = scSize.x / resRatio;
        else if (resRatio < winRatio)
            scSize.x = scSize.y * resRatio;
        
        scOffset.x = (winSize.x - scSize.x) / 2.f;
        scOffset.y = (winSize.y - scSize.y) / 2.f;
    }
    
    static int findHighestFittingScale(int base, int target) {
        int scale = 1;
        
        while (base * scale <= target)
            scale++;
        
        return std::max(scale - 1, 1);
    }
    
    /* Returns whether a new scale was found */
    bool findHighestIntegerScale()
    {
        Vec2i newScale(findHighestFittingScale(scRes.x, winSize.x),
                       findHighestFittingScale(scRes.y, winSize.y));
        
        if (threadData->config.fixedAspectRatio)
        {
            /* Limit both factors to the smaller of the two */
            newScale.x = newScale.y = std::min(newScale.x, newScale.y);
        }
        
        if (newScale == integerScaleFactor)
            return false;
        
        integerScaleFactor = newScale;
        return true;
    }
    
    void rebuildIntegerScaleBuffer()
    {
        TEXFBO::fini(integerScaleBuffer);
        TEXFBO::init(integerScaleBuffer);
        TEXFBO::allocEmpty(integerScaleBuffer, scRes.x * integerScaleFactor.x,
                           scRes.y * integerScaleFactor.y);
        TEXFBO::linkFBO(integerScaleBuffer);
    }
    
    bool integerScaleStepApplicable() const
    {
        if (!integerScaleActive)
            return false;
        
        if (integerScaleFactor.x < 1 || integerScaleFactor.y < 1) // XXX should be < 2, this is for testing only
            return false;
        
        return true;
    }
    
    /* Runa: (re)compute the FPS limiter's target from the game's own frame
     * rate and the current turbo multiplier (RUNA-360). Single funnel for
     * both inputs, so Graphics.frame_rate= and a turbo toggle can't clobber
     * each other -- whichever changed, the target is derived from both.
     *
     * Returns early in exactly the two configurations where the limiter is
     * deliberately not in charge of pacing, matching the constructor's own
     * branching: syncToRefreshrate (vsync drives the clock) and a negative
     * fixedFramerate (explicitly uncapped). Turbo is a no-op in both -- with
     * no frame cap to raise there is nothing to speed up. Neither is
     * reachable from Runa, which leaves all three at their defaults
     * (syncToRefreshrate=false, fixedFramerate=0). */
    void applyFPSLimit() {
        /* Explicitly uncapped: there is no frame cap to raise, so turbo has
         * nothing to act on. Unchanged. */
        if (threadData->config.fixedFramerate < 0)
            return;

        /* Runa (RUNA-542): syncToRefreshrate used to return here as well, on
         * the reasoning that vsync drives the clock. It does -- but the
         * consequence was that Graphics::Graphics had set
         * fpsLimiter.disabled = true (graphics.cpp:1291), which makes delay()
         * a no-op AND frameSkipRequired() permanently false, so turbo was a
         * silent, total no-op: the button cycled 2x/3x/4x and the engine
         * ignored it. Four games in the local library ship this
         * (two of them Korean) and
         * Runa never writes the key, so it is whatever the game shipped.
         *
         * While turbo is engaged the limiter takes pacing over at
         * refreshRate * mult and hands it straight back at 1.0x. The swap
         * still blocks on vsync (main.cpp:559 sets swap interval 1 for this
         * config), which is exactly why the skip path is what makes headway
         * here -- and why it had to grow its render floor first. */
        if (threadData->config.syncToRefreshrate) {
            /* Runa (RUNA-557): the battery-saver divisor has to force the same
             * takeover turbo does, for a different reason. Under this config the
             * limiter is left disabled and pacing comes entirely from the
             * BLOCKING swap (main.cpp:559 sets swap interval 1) -- and the
             * divisor's whole mechanism is to skip that swap. Leave the limiter
             * disabled and every skipped frame has no brake at all, so the game
             * speeds up: precisely the failure the divisor is designed not to
             * have. Target stays syncBaseRate * 1.0x here, i.e. the rate the
             * game already ran at; only the SOURCE of the pacing moves, from
             * the swap to the limiter's nanosleep.
             *
             * Four library games ship syncToRefreshrate
             * and Runa never writes
             * the key, so this is reachable and untestable from the default
             * config -- check it on one of those four specifically. */
            const bool runaDivisorEngaged =
                runa_render_divisor.load(std::memory_order_relaxed) > 1;
            if (appliedSpeedMult <= 1.0 && !runaDivisorEngaged) {
                fpsLimiter.disabled = true;
                return;
            }

            double syncTarget = (double)(syncBaseRate > 0 ? syncBaseRate : frameRate)
                                * appliedSpeedMult;
            if (syncTarget < 1.0)    syncTarget = 1.0;
            if (syncTarget > 1000.0) syncTarget = 1000.0;

            fpsLimiter.setDesiredFPS((uint16_t)syncTarget);
            fpsLimiter.disabled = false;
            return;
        }

        int base = threadData->config.fixedFramerate > 0
                     ? threadData->config.fixedFramerate
                     : frameRate;

        /* setDesiredFPS takes a uint16_t and divides by it -- clamp both ends
         * so neither a pathological frame_rate nor a large multiplier can
         * produce 0 (division by zero) or wrap. */
        double target = (double)base * appliedSpeedMult;
        if (target < 1.0)    target = 1.0;
        if (target > 1000.0) target = 1000.0;

        fpsLimiter.setDesiredFPS((uint16_t)target);
    }

    /* Runa: true while turbo is engaged (RUNA-360). Read at the frame-skip
     * decision in Graphics::update() so turbo can drop render frames to keep
     * logic on schedule on a GPU-bound device, WITHOUT writing useFrameSkip
     * -- that field is settable from Ruby (Graphics.frameskip=) and takes
     * priority over the config value, so overwriting it would silently
     * discard the game's own choice once turbo switched off again. */
    bool speedUpActive() const { return appliedSpeedMult > 1.0; }

    void checkResize(bool skipIntScaleBuffer = false) {
        if (threadData->windowSizeMsg.poll(winSize)) {
            /* Query the actual size in pixels, not units */
            Vec2i drawableSize(winSize);
            threadData->drawableSizeMsg.poll(drawableSize);
            
            backingScaleFactor = drawableSize.x / winSize.x;
            winSize = drawableSize;
            
            /* Make sure integer buffers are rebuilt before screen offsets are
             * calculated so we have the final allocated buffer size ready */
            if (integerScaleActive && findHighestIntegerScale() && !skipIntScaleBuffer)
                rebuildIntegerScaleBuffer();
            
            /* some GL drivers change the viewport on window resize */
            glState.viewport.refresh();
            recalculateScreenSize(threadData->config.fixedAspectRatio);
            updateScreenResoRatio(threadData);
            
            SDL_Rect screen = {scOffset.x, scOffset.y, scSize.x, scSize.y};
            threadData->ethread->notifyGameScreenChange(screen);

            /* Runa: patch #22 -- dump checkResize's actual computed state
             * for the screen-centering investigation. See build-mkxpz.sh
             * for the full reasoning. threadData->argv0 holds the resolved
             * game root path (set by Runa's own bridge). */
            static int runaGraphicsDebugCount = 0;
            if (runaGraphicsDebugCount < 20 && threadData->argv0) {
                std::string runaDebugPath = std::string(threadData->argv0) + "/runa_graphics_internal.txt";
                FILE *runaDebugFile = fopen(runaDebugPath.c_str(), "a");
                if (runaDebugFile) {
                    fprintf(runaDebugFile,
                        "winSize=%dx%d scRes=%dx%d scSize=%dx%d scOffset=%d,%d "
                        "backingScaleFactor=%.3f integerScaleActive=%d integerScaleFactor=%d,%d "
                        "fixedAspectRatio=%d lastMileScaling=%d\n",
                        winSize.x, winSize.y, scRes.x, scRes.y, scSize.x, scSize.y,
                        scOffset.x, scOffset.y, (double)backingScaleFactor,
                        (int)integerScaleActive, integerScaleFactor.x, integerScaleFactor.y,
                        (int)threadData->config.fixedAspectRatio, (int)integerLastMileScaling);
                    fclose(runaDebugFile);
                }
                runaGraphicsDebugCount++;
            }
        }
    }
    
    void checkShutDownReset() {
        shState->checkShutdown();
        shState->checkReset();
    }
    
    void shutdown() {
        threadData->rqTermAck.set();
        shState->texPool().disable();
        
        scriptBinding->terminate();
    }
    
    void swapGLBuffer() {
        fpsLimiter.delay();
        SDL_GL_SwapWindow(threadData->window);
        
        ++frameCount;
        
        threadData->ethread->notifyFrame();
    }
    
    void compositeToBuffer(TEXFBO &buffer) {
        compositeToBufferScaled(buffer, scRes.x, scRes.y);
    }

    void compositeToBufferScaled(TEXFBO &buffer, int destWidth, int destHeight) {
        screen.composite();
        
        int scaleIsSpecial = GLMeta::blitScaleIsSpecial(buffer, false, IntRect(0, 0, destWidth, destHeight), screen.getPP().frontBuffer(), IntRect(0, 0, scRes.x, scRes.y));

        GLMeta::blitBegin(buffer, false, scaleIsSpecial);
        GLMeta::blitSource(screen.getPP().frontBuffer(), scaleIsSpecial);
        GLMeta::blitRectangle(IntRect(0, 0, scRes.x, scRes.y), IntRect(0, 0, destWidth, destHeight));
        GLMeta::blitEnd();
    }
    
    void metaBlitBufferFlippedScaled(int scaleIsSpecial) {
        metaBlitBufferFlippedScaled(scRes, scaleIsSpecial);
        GLMeta::blitRectangle(
                              IntRect(0, 0, scRes.x, scRes.y),
                              IntRect(scOffset.x,
                                      (scSize.y + scOffset.y),
                                      scSize.x,
                                      -scSize.y),
                              GLMeta::smoothScalingMethod(scaleIsSpecial) == Bilinear);
    }
    
    void metaBlitBufferFlippedScaled(const Vec2i &sourceSize, int scaleIsSpecial, bool forceNearestNeighbor=false) {
        GLMeta::blitRectangle(IntRect(0, 0, sourceSize.x, sourceSize.y),
                              IntRect(scOffset.x, scSize.y+scOffset.y, scSize.x, -scSize.y),
                              !forceNearestNeighbor && GLMeta::smoothScalingMethod(scaleIsSpecial) == Bilinear);
    }
    
    void redrawScreen() {
        /* Runa: patch #24 -- debug Switch A (disable all rendering).
         * Skips the actual GPU composite/blit/present but still counts
         * this as a completed frame for FPS averaging, so frame-pacing
         * logic elsewhere is unaffected. Off (0) unless the user opts
         * in. See build-mkxpz.sh patch #24. */
        if (runa_dbg_switch_a) {
            updateAvgFPS();
            return;
        }

        /* Runa: battery saver (RUNA-557) -- skip the composite/blit/present on
         * all but every Nth frame, while leaving the frame BOUNDARY completely
         * intact.
         *
         * Everything swapGLBuffer() does apart from the present is replicated
         * here deliberately, and each line is load-bearing:
         *
         *   fpsLimiter.delay()  -- the pacing. Skipping it would let the game
         *       run as fast as Ruby can go on every skipped frame. Note this is
         *       ALSO why applyFPSLimit() has to take pacing over for a
         *       syncToRefreshrate game while the divisor is engaged: under that
         *       config the limiter is disabled and the BLOCKING SWAP is the only
         *       brake, so removing the swap without enabling the limiter is
         *       exactly the accelerate-the-game bug.
         *   ++frameCount        -- Graphics.frame_count is game-visible timing.
         *       34 sites in one game drive animations off it, so it must advance
         *       once per Graphics::update whether or not anything was drawn.
         *   notifyFrame()       -- EventThread's frame signal; the input latch
         *       and the FPS accounting downstream of it expect one per frame.
         *   updateAvgFPS()      -- feeds Graphics.average_frame_rate AND
         *       Input::recalcRepeat (RUNA-542). Called on every frame rather
         *       than only presented ones, precisely so key-repeat timing does
         *       not change when the divisor is engaged.
         *
         * Deliberately NOT SDL_GL_SwapWindow: not presenting is the entire
         * saving. The display simply keeps showing the previous frame.
         *
         * The counter is frameCount rather than a private one so the pattern is
         * stable across a divisor change and cannot drift. It is `int`
         * (graphics.cpp:835), so the modulo stays signed -- no promotion
         * warning, and wrapping is ~414 days of continuous play at 60 fps.
         *
         * This is NOT debug Switch A. That one returns above without pacing,
         * counting or notifying -- which is fine for a rendering-disabled debug
         * mode and would be a correctness bug here. */
        {
            const int div = runa_render_divisor.load(std::memory_order_relaxed);
            if (div > 1 && (frameCount % div) != 0) {
                fpsLimiter.delay();
                ++frameCount;
                threadData->ethread->notifyFrame();
                updateAvgFPS();
                return;
            }
        }

        screen.composite();
        
        // maybe unspaghetti this later
        if (integerScaleStepApplicable() && !integerLastMileScaling)
        {
            int scaleIsSpecial = GLMeta::blitScaleIsSpecial(integerScaleBuffer, false, IntRect(0, 0, scSize.x, scSize.y), screen.getPP().frontBuffer(), IntRect(0, 0, scRes.x, scRes.y));

            GLMeta::blitBeginScreen(winSize, scaleIsSpecial);
            GLMeta::blitSource(screen.getPP().frontBuffer(), scaleIsSpecial);
            
            FBO::clear();
            metaBlitBufferFlippedScaled(scRes, scaleIsSpecial, true);
            GLMeta::blitEnd();
            
            swapGLBuffer();
            updateAvgFPS();
            return;
        }
        
        if (integerScaleStepApplicable())
        {
            int scaleIsSpecial = GLMeta::blitScaleIsSpecial(integerScaleBuffer, false, IntRect(0, 0, integerScaleBuffer.width, integerScaleBuffer.height), screen.getPP().frontBuffer(), IntRect(0, 0, scRes.x, scRes.y));

            assert(integerScaleBuffer.tex != TEX::ID(0));
            GLMeta::blitBegin(integerScaleBuffer, false, scaleIsSpecial);
            GLMeta::blitSource(screen.getPP().frontBuffer(), scaleIsSpecial);
            
            GLMeta::blitRectangle(IntRect(0, 0, scRes.x, scRes.y),
                                  IntRect(0, 0, integerScaleBuffer.width, integerScaleBuffer.height),
                                  false);
            
            GLMeta::blitEnd();
        }
        

        Vec2i sourceSize;

        if (integerScaleActive)
        {
            sourceSize = Vec2i(integerScaleBuffer.width, integerScaleBuffer.height);
        }
        else
        {
            sourceSize = scRes;
        }

        int scaleIsSpecial = GLMeta::blitScaleIsSpecial(integerScaleBuffer, false, IntRect(0, 0, scSize.x, scSize.y), integerScaleActive ? integerScaleBuffer : screen.getPP().frontBuffer(), IntRect(0, 0, sourceSize.x, sourceSize.y));

        GLMeta::blitBeginScreen(winSize, scaleIsSpecial);
        //GLMeta::blitSource(screen.getPP().frontBuffer(), scaleIsSpecial);

        if (integerScaleActive)
        {
            GLMeta::blitSource(integerScaleBuffer, scaleIsSpecial);
        }
        else
        {
            GLMeta::blitSource(screen.getPP().frontBuffer(), scaleIsSpecial);
        }
        
        FBO::clear();
        metaBlitBufferFlippedScaled(sourceSize, scaleIsSpecial);
        
        GLMeta::blitEnd();
        
        swapGLBuffer();
        
        updateAvgFPS();
    }
    
    void checkSyncLock() {
        if (!threadData->syncPoint.mainSyncLocked())
            return;

        /* Runa: patch #26 -- observational log for checkSyncLock's
         * waitMainSync() wait (see build-mkxpz.sh). Distinct from
         * patch #24's rqWindowAdjust logging above. */
        runa_dbg_log("Graphics::checkSyncLock() -- mainSyncLocked()==true, entering waitMainSync()");
        Uint32 runaSyncWaitStart = SDL_GetTicks();

        /* Releasing the GL context before sleeping and making it
         * current again on wakeup seems to avoid the context loss
         * when the app moves into the background on Android */
        SDL_GL_MakeCurrent(threadData->window, 0);
        threadData->syncPoint.waitMainSync();
        SDL_GL_MakeCurrent(threadData->window, glCtx);

        char runaSyncMsg[128];
        snprintf(runaSyncMsg, sizeof(runaSyncMsg),
            "Graphics::checkSyncLock() -- waitMainSync() returned after %ums",
            (unsigned)(SDL_GetTicks() - runaSyncWaitStart));
        runa_dbg_log(runaSyncMsg);

        fpsLimiter.resetFrameAdjust();
    }
    
    double averageFPS() {
        double ret = 0;
        SDL_LockMutex(avgFPSLock);
        for (double times : avgFPSData)
            ret += times;
        
        ret = 1 / (ret / avgFPSData.size());
        SDL_UnlockMutex(avgFPSLock);
        return ret;
    }
    
    void setLock(bool force = false) {
        if (!(force || multithreadedMode)) return;
        
        SDL_LockMutex(glResourceLock);
        SDL_GL_MakeCurrent(threadData->window, threadData->glContext);
    }
    
    void releaseLock(bool force = false) {
        if (!(force || multithreadedMode)) return;
        
        SDL_UnlockMutex(glResourceLock);
    }

    void updateAvgFPS() {
        SDL_LockMutex(avgFPSLock);
        if (avgFPSData.size() > 40)
            avgFPSData.erase(avgFPSData.begin());
        
        /* Runa (RUNA-542): realTime(), not runTime(). This measures the
         * DEVICE -- it feeds Graphics.average_frame_rate and, through
         * Graphics::update, Input::recalcRepeat. Sampling it on the
         * turbo-scaled clock would divide the reported rate by the multiplier
         * (renders are only sampled here, so at 4x a real 30 fps would report
         * 7.5) and collapse the key-repeat thresholds derived from it. */
        double time = shState->realTime();
        avgFPSData.push_back(time - last_avg_update);
        last_avg_update = time;
        SDL_UnlockMutex(avgFPSLock);
    }
};

Graphics::Graphics(RGSSThreadData *data) {
    p = new GraphicsPrivate(data);
    if (data->config.syncToRefreshrate) {
        p->frameRate = data->refreshRate;
        /* Runa (RUNA-542): kept for applyFPSLimit's turbo takeover, which
         * must not follow a game's later Graphics.frame_rate= write. */
        p->syncBaseRate = data->refreshRate;
        p->fpsLimiter.disabled = true;
    } else if (data->config.fixedFramerate > 0) {
        p->fpsLimiter.setDesiredFPS(data->config.fixedFramerate);
    } else if (data->config.fixedFramerate < 0) {
        p->fpsLimiter.disabled = true;
    }
}

Graphics::~Graphics() { delete p; }

double Graphics::getDelta() {
    return shState->runTime() - p->last_update;
}

double Graphics::lastUpdate() {
    return p->last_update;
}

void Graphics::update(bool checkForShutdown) {
    /* Runa: patch #24 -- REAL FIX for one game's post-battle
     * freeze (root-cause isolation switch E and the observational log
     * are kept, now layered on top of the fix below).
     *
     * Root cause (confirmed via source read, not guessed): AtomicFlag::
     * wait() (src/util/sdl-util.h) is `while (SDL_AtomicGet(&atom)) {}`
     * -- a true, unbounded busy-spin. This call site waits on
     * rqWindowAdjust, set by Graphics.resize_screen/resize_window/
     * center/scale= (via EventThread::requestWindowResize/Reposition/
     * Center) and only cleared once the EventThread's own SDL_WaitEvent
     * loop processes the matching REQUEST_WIN* event. On iOS the window
     * is always fullscreen -- SDL_SetWindowSize is a documented no-op
     * there (see patch #23's own comments) -- so this wait buys nothing
     * on this platform, while still carrying the full downside: if the
     * EventThread is ever slow to process that event for any reason,
     * the RGSS thread spins here with zero Ruby-level visibility (this
     * runs before any Ruby code), for however long it takes. Matches
     * the reported symptom exactly: pbFainted and
     * pbDisplayPausedMessage (two otherwise-unrelated methods, both of
     * which call Graphics.update() every loop iteration) observed
     * hanging for 90-274s in runa_compat.log, then resolving on their
     * own -- a livelock/priority-inversion signature, not a permanent
     * deadlock.
     *
     * Fix: bound the wait to 250ms. If rqWindowAdjust hasn't cleared by
     * then, give up and proceed anyway instead of continuing to spin.
     * Safe by construction: the normal case (flag clears in
     * microseconds, as it should) is completely unaffected -- the
     * bound is never reached. The only behavior change is the stuck
     * case, where a single ~250ms stutter replaces what was previously
     * an unbounded freeze. Whatever window-adjust request is still
     * technically pending keeps getting processed by the EventThread
     * on its own schedule regardless of whether this call waited for
     * it -- proceeding early costs at most one frame rendered against
     * a stale scRes/winSize, not a functional loss. SDL_Delay(1)
     * between checks also avoids burning a full CPU core while
     * waiting, unlike the original unbounded spin. Switch E
     * (debug-only, off by default) remains available for an even
     * harder bypass (zero wait) if needed for testing.
     * See build-mkxpz.sh patch #24 for the full reasoning. */
    bool runaWinAdjWasSet = (bool)p->threadData->rqWindowAdjust;
    if (runaWinAdjWasSet) {
        char runaMsg[128];
        snprintf(runaMsg, sizeof(runaMsg),
            "rqWindowAdjust SET at Graphics::update() entry -- %s",
            runa_dbg_switch_e ? "BYPASSING (switch E)" : "bounded wait (250ms cap)");
        runa_dbg_log(runaMsg);
    }
    if (!runa_dbg_switch_e) {
        Uint32 runaWaitStart = SDL_GetTicks();
        while ((bool)p->threadData->rqWindowAdjust) {
            if ((Uint32)(SDL_GetTicks() - runaWaitStart) >= 250) {
                runa_dbg_log("rqWindowAdjust: gave up after 250ms -- proceeding anyway (real fix, patch #24)");
                break;
            }
            SDL_Delay(1);
        }
    }
    if (runaWinAdjWasSet)
        runa_dbg_log("rqWindowAdjust resolved (cleared, bypassed by switch E, or timed out)");

    /* Runa: pick up any pending turbo/fast-forward change (RUNA-360).
     * The UI thread only ever stores to the atomic; all limiter mutation
     * happens here, on the RGSS thread that owns it. resetFrameAdjust()
     * discards the timing debt accumulated at the old rate -- without it,
     * switching speeds hands the limiter a large stale idealDiff and the
     * first moments after a toggle either sprint or stall. */
    {
        double want = runa_speed_multiplier.load(std::memory_order_relaxed);
        if (want != p->appliedSpeedMult) {
            p->appliedSpeedMult = want;
            p->applyFPSLimit();
            p->fpsLimiter.resetFrameAdjust();
        }
    }

    /* Runa (RUNA-557): same pickup for the battery-saver divisor, and it must
     * re-run applyFPSLimit() for the syncToRefreshrate takeover documented
     * there -- engaging or releasing the divisor is what moves pacing between
     * the blocking swap and the limiter, so the limiter's disabled flag is only
     * correct if it is recomputed on the transition. Tracked with a mirror of
     * the last applied value for the same reason turbo is: only a CHANGE may
     * touch the limiter, since resetFrameAdjust() discards real timing debt and
     * calling it every frame would stop the limiter ever catching up. */
    {
        int wantDiv = runa_render_divisor.load(std::memory_order_relaxed);
        if (wantDiv != p->appliedRenderDivisor) {
            p->appliedRenderDivisor = wantDiv;
            p->applyFPSLimit();
            p->fpsLimiter.resetFrameAdjust();
        }
    }

    p->last_update = shState->runTime();

    // update Input.repeat timing, rounding the framerate to the nearest 2
    {
        static const double mult = 2.0;
        double afr = std::abs(averageFrameRate()); // abs shouldn't be necessary but that's ok
        afr += mult / 2;
        afr -= std::fmod(afr, mult);
        shState->input().recalcRepeat(std::floor(afr));
    }
    
    if (checkForShutdown)
        p->checkShutDownReset();
    
    p->checkSyncLock();
    
    
#ifdef MKXPZ_STEAM
    if (STEAMSHIM_alive())
        STEAMSHIM_pump();
#endif
    
    if (p->frozen)
        return;
    
    if (p->fpsLimiter.frameSkipRequired()) {
        /* Runa: `|| speedUpActive()` (RUNA-360) -- see speedUpActive's comment
         * for why turbo is OR'd in here instead of writing useFrameSkip. */
        if (p->useFrameSkip || p->speedUpActive()) {
            /* Runa (RUNA-542): ...but never for longer than
             * RUNA_MAX_SKIP_INTERVAL_MS of real time. Upstream's skip path is
             * unbounded, which was nearly dead code -- config.frameSkip
             * defaults to false (config.cpp:155) and only one game
             * reaches it, from its own Options screen
             * (Options.rb:504, ClientData.rb:57) -- and became the whole
             * defect once RUNA-360 started OR'ing turbo into it: whenever a
             * real frame costs more wall time than the raised tpf (6.25ms at
             * 4x on a 40 FPS RGSS1 game), EVERY subsequent frame returns here
             * before redrawScreen() until the limiter catches up, and the
             * display simply stops.
             *
             * Frame-counted animations then complete inside one skip run and
             * are never drawn: one game's mining swing is 22 ticks of
             * MiningGameCursor@counter over an 11-pose sheet, and a ledge jump
             * is @jump_peak * 2 (~12-20) ticks of update_jump. Both read as
             * "the action did nothing" -- which is exactly how they were
             * reported.
             *
             * A real-time floor rather than a skip COUNT, because a count caps
             * the speedup itself: skips are nearly free while behind
             * schedule (delay() computes toDelay <= 0 and does not sleep), so
             * the cost of a skipped frame is the game's own Ruby work. At 4x
             * with a ~16ms render this yields one render plus ~4 skipped
             * frames per 33ms -- ~150 logic fps against a 160 target, i.e. the
             * guarantee costs almost nothing and buys a 30 fps display floor.
             *
             * Deliberately applied to useFrameSkip too, not only to turbo. A
             * game asking for frameskip is asking not to fall behind, never
             * for a frozen screen -- and one game exposes it as a player
             * setting, so the same unbounded run was reachable there with no
             * turbo involved. */
            if (SDL_GetTicks() - p->lastRenderTicks < RUNA_MAX_SKIP_INTERVAL_MS) {
                /* Skip frame */
                p->fpsLimiter.delay();
                ++p->frameCount;
                p->threadData->ethread->notifyFrame();

                /* Runa (RUNA-542): patch #67's frame bump belongs on THIS path
                 * too. TexPool::request refuses to reuse any texture whose
                 * frame == curFrame (texpool.cpp:153) and nextFrame() is the
                 * only thing that advances it -- so while this early return
                 * bypassed it, every texture released during a skip run stayed
                 * un-reusable for the whole run and every request allocated a
                 * fresh TEXFBO instead. That made each rendered frame slower,
                 * which lengthened the skip run, which allocated more: a
                 * feedback loop that presents as the game hanging until turbo
                 * is switched off.
                 *
                 * Placed last, mirroring the rendered path: the invariant is
                 * "released during this frame is not reusable during this
                 * frame", which is about the frame boundary, not about
                 * redrawScreen(). */
                shState->texPool().nextFrame();

                return;
            }

            /* Floor reached -- fall through and render one frame. The frame
             * adjust is deliberately NOT reset: the debt is real, so the next
             * frame skips again immediately and the steady state is one
             * rendered frame per run of skips, which is the guarantee. */
        } else {
            /* Just reset frame adjust counter */
            p->fpsLimiter.resetFrameAdjust();
        }
    }
    
    p->checkResize();
    p->redrawScreen();
    p->lastRenderTicks = SDL_GetTicks();

    /* Runa patch #67 (RUNA-453) -- AFTER the frame is presented, so a texture
     * released during it is only reusable once its blits have been submitted.
     * Placed here rather than at the top of update() for exactly that reason:
     * at the top, a texture released earlier in the same Ruby frame would
     * become reusable before redrawScreen() had run. */
    shState->texPool().nextFrame();
}

void Graphics::freeze() {
    p->frozen = true;
    
    p->checkShutDownReset();
    p->checkResize();
    
    /* Capture scene into frozen buffer */
    p->compositeToBuffer(p->frozenScene);
}

void Graphics::transition(int duration, const char *filename, int vague) {
    p->checkSyncLock();
    
    if (!p->frozen)
        return;
    
    vague = clamp(vague, 1, 256);
    Bitmap *transMap = *filename ? new Bitmap(filename) : 0;
    
    setBrightness(255);
    
    /* Capture new scene */
    p->screen.composite();
    
    /* The PP frontbuffer will hold the current scene after the
     * composition step. Since the backbuffer is unused during
     * the transition, we can reuse it as the target buffer for
     * the final rendered image. */
    TEXFBO &currentScene = p->screen.getPP().frontBuffer();
    TEXFBO &transBuffer = p->screen.getPP().backBuffer();
    
    /* If no transition bitmap is provided,
     * we can use a simplified shader */
    TransShader &transShader = shState->shaders().trans;
    SimpleTransShader &simpleShader = shState->shaders().simpleTrans;
    
    // Handle high-res.
    Vec2i transSize(p->scResLores.x, p->scResLores.y);

    if (transMap) {
        TransShader &shader = transShader;
        shader.bind();
        shader.applyViewportProj();
        shader.setFrozenScene(p->frozenScene.tex);
        shader.setCurrentScene(currentScene.tex);
        if (transMap->hasHires()) {
            Debug() << "BUG: High-res Graphics transMap not implemented";
        }
        shader.setTransMap(transMap->getGLTypes().tex);
        shader.setVague(vague / 256.0f);
        shader.setTexSize(transSize);
    } else {
        SimpleTransShader &shader = simpleShader;
        shader.bind();
        shader.applyViewportProj();
        shader.setFrozenScene(p->frozenScene.tex);
        shader.setCurrentScene(currentScene.tex);
        shader.setTexSize(transSize);
    }
    
    glState.blend.pushSet(false);
    
    for (int i = 0; i < duration; ++i) {
        /* We need to clean up transMap properly before
         * a possible longjmp, so we manually test for
         * shutdown/reset here */
        if (p->threadData->rqTerm) {
            glState.blend.pop();
            delete transMap;
            p->shutdown();
            return;
        }
        
        if (p->threadData->rqReset) {
            glState.blend.pop();
            delete transMap;
            scriptBinding->reset();
            return;
        }
        
        p->checkSyncLock();
        
        const float prog = i * (1.0f / duration);
        
        if (transMap) {
            transShader.bind();
            transShader.setProg(prog);
        } else {
            simpleShader.bind();
            simpleShader.setProg(prog);
        }
        
        /* Draw the composed frame to a buffer first
         * (we need this because we're skipping PingPong) */
        FBO::bind(transBuffer.fbo);
        FBO::clear();
        p->screenQuad.draw();
        
        p->checkResize();
        
        /* Then blit it flipped and scaled to the screen */
        FBO::unbind();
        FBO::clear();
        
        int scaleIsSpecial = GLMeta::blitScaleIsSpecial(p->integerScaleBuffer, false, IntRect(0, 0, p->scSize.x, p->scSize.y), transBuffer, IntRect(0, 0, p->scRes.x, p->scRes.y));

        GLMeta::blitBeginScreen(Vec2i(p->winSize), scaleIsSpecial);
        GLMeta::blitSource(transBuffer, scaleIsSpecial);
        p->metaBlitBufferFlippedScaled(scaleIsSpecial);
        GLMeta::blitEnd();
        
        p->swapGLBuffer();
        /* Call this manually, as redrawScreen() is not called during this loop. */
        p->updateAvgFPS();
    }
    
    glState.blend.pop();
    
    delete transMap;
    
    p->frozen = false;
}

void Graphics::frameReset() {p->fpsLimiter.resetFrameAdjust();}

static void guardDisposed() {}

DEF_ATTR_RD_SIMPLE(Graphics, FrameRate, int, p->frameRate)

DEF_ATTR_SIMPLE(Graphics, FrameCount, int, p->frameCount)

void Graphics::setFrameRate(int value) {
    p->frameRate = std::max(value, 1);

    /* Runa (RUNA-360): was an inline setDesiredFPS(p->frameRate) behind the
     * same two early-returns applyFPSLimit now carries itself. Routed through
     * the shared helper so a game changing Graphics.frame_rate mid-session
     * keeps whatever turbo multiplier is engaged instead of silently
     * resetting the pace to 1x. */
    p->applyFPSLimit();
    //shState->input().recalcRepeat((unsigned int)p->frameRate);
}

double Graphics::averageFrameRate() {
    return p->averageFPS();
}

void Graphics::wait(int duration) {
    for (int i = 0; i < duration; ++i) {
        p->checkShutDownReset();
        p->redrawScreen();
    }
}

void Graphics::fadeout(int duration) {
    FBO::unbind();
    
    float curr = p->brightness;
    float diff = 255.0f - curr;
    
    for (int i = duration - 1; i > -1; --i) {
        setBrightness(diff + (curr / duration) * i);
        
        if (p->frozen) {
            int scaleIsSpecial = GLMeta::blitScaleIsSpecial(p->integerScaleBuffer, false, IntRect(0, 0, p->scSize.x, p->scSize.y), p->frozenScene, IntRect(0, 0, p->scRes.x, p->scRes.y));

            GLMeta::blitBeginScreen(p->scSize, scaleIsSpecial);
            GLMeta::blitSource(p->frozenScene, scaleIsSpecial);
            
            FBO::clear();
            p->metaBlitBufferFlippedScaled(scaleIsSpecial);
            
            GLMeta::blitEnd();
            
            p->swapGLBuffer();
        } else {
            update();
        }
    }
}

void Graphics::fadein(int duration) {
    FBO::unbind();
    
    float curr = p->brightness;
    float diff = 255.0f - curr;
    
    for (int i = 1; i <= duration; ++i) {
        setBrightness(curr + (diff / duration) * i);
        
        if (p->frozen) {
            int scaleIsSpecial = GLMeta::blitScaleIsSpecial(p->integerScaleBuffer, false, IntRect(0, 0, p->scSize.x, p->scSize.y), p->frozenScene, IntRect(0, 0, p->scRes.x, p->scRes.y));

            GLMeta::blitBeginScreen(p->scSize, scaleIsSpecial);
            GLMeta::blitSource(p->frozenScene, scaleIsSpecial);
            
            FBO::clear();
            p->metaBlitBufferFlippedScaled(scaleIsSpecial);
            
            GLMeta::blitEnd();
            
            p->swapGLBuffer();
        } else {
            update();
        }
    }
}

Bitmap *Graphics::snapToBitmap() {
    p->screen.composite();

    if (shState->config().enableHires) {
        // TODO: Maybe don't reconstruct this struct every time?
        TEXFBO tf;
        tf.width = width();
        tf.height = height();
        tf.selfHires = &p->screen.getPP().frontBuffer();

        return new Bitmap(tf);
    }

    return new Bitmap(p->screen.getPP().frontBuffer());
}

int Graphics::width() const { return p->scResLores.x; }

int Graphics::height() const { return p->scResLores.y; }

int Graphics::widthHires() const { return p->scRes.x; }

int Graphics::heightHires() const { return p->scRes.y; }

bool Graphics::isPingPongFramebufferActive() const {
    return p->screen.getPP().frontBuffer().fbo == FBO::boundFramebufferID || p->screen.getPP().backBuffer().fbo == FBO::boundFramebufferID;
}

int Graphics::displayContentWidth() const {
    return p->scSize.x;
}

int Graphics::displayContentHeight() const {
    return p->scSize.y;
}

int Graphics::displayWidth() const {
    SDL_DisplayMode dm{};
    SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(shState->sdlWindow()), &dm);
    return dm.w / p->backingScaleFactor;
}

int Graphics::displayHeight() const {
    SDL_DisplayMode dm{};
    SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(shState->sdlWindow()), &dm);
    return dm.h / p->backingScaleFactor;
}

void Graphics::resizeScreen(int width, int height) {
    p->threadData->rqWindowAdjust.wait();
    p->checkResize(true);
    
    Vec2i sizeLores(width, height);

    if (shState->config().enableHires) {
        double framebufferScalingFactor = shState->config().framebufferScalingFactor;
        width = (int)lround(framebufferScalingFactor * width);
        height = (int)lround(framebufferScalingFactor * height);
    }

    Vec2i size(width, height);
    
    if (p->scRes == size && p->scResLores == sizeLores)
        return;
    
    p->scRes = size;
    p->scResLores = sizeLores;
    
    p->screen.setResolution(width, height);
    
    if (p->integerScaleActive) {
        /* Runa: patch #23 -- recompute centering for the new scRes.
         * findHighestIntegerScale() must run for the NEW scRes before
         * rebuilding the buffer -- otherwise the buffer is rebuilt using
         * whatever integerScaleFactor was last computed for the OLD
         * scRes. See build-mkxpz.sh patch #23 for the full reasoning. */
        p->findHighestIntegerScale();
        p->rebuildIntegerScaleBuffer();
    }

    /* Runa: patch #23 (continued) -- recalculate scOffset/scSize against
     * the CURRENT winSize now that scRes has changed. Upstream never does
     * this here because desktop platforms' requestWindowResize() below
     * actually shrinks the OS window, indirectly re-triggering this via a
     * real resize event; iOS's window can't shrink, so nothing else ever
     * would. No-op for a game that never calls resize_screen, or whose
     * resize_screen call doesn't change the scRes/winSize relationship
     * (e.g. same aspect ratio as before). See build-mkxpz.sh for reasoning. */
    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);
    p->updateScreenResoRatio(p->threadData);

    /* Runa patch #81b (2026-11-13): the patch #22 geometry dump only fires on a
     * window-size message, so a game's own resize_screen (Essentials'
     * Sprite_Resizer: 640x480 -> 512x384) never reached it. Same file, same
     * 20-line cap per process, one line per actual change. For the iPad
     * "Sharp text" framing bug (hires on, iPad mini 6). */
    {
        static int runaResizeDebugCount = 0;
        if (runaResizeDebugCount < 20 && p->threadData->argv0) {
            std::string runaDebugPath = std::string(p->threadData->argv0) + "/runa_graphics_internal.txt";
            FILE *runaDebugFile = fopen(runaDebugPath.c_str(), "a");
            if (runaDebugFile) {
                fprintf(runaDebugFile,
                    "resizeScreen lores=%dx%d scRes=%dx%d winSize=%dx%d scSize=%dx%d scOffset=%d,%d "
                    "backingScaleFactor=%.3f enableHires=%d fbScale=%.3f texScale=%.3f\n",
                    sizeLores.x, sizeLores.y, p->scRes.x, p->scRes.y, p->winSize.x, p->winSize.y,
                    p->scSize.x, p->scSize.y, p->scOffset.x, p->scOffset.y,
                    (double)p->backingScaleFactor, (int)shState->config().enableHires,
                    (double)shState->config().framebufferScalingFactor,
                    (double)shState->config().textureScalingFactor);
                fclose(runaDebugFile);
            }
            runaResizeDebugCount++;
        }
    }

    TEXFBO::allocEmpty(p->frozenScene, width, height);
    
    FloatRect screenRect(0, 0, width, height);
    p->screenQuad.setTexPosRect(screenRect, screenRect);
    
    glState.scissorBox.set(IntRect(0, 0, p->scRes.x, p->scRes.y));
    
    shState->eThread().requestWindowResize(width, height);
}

void Graphics::resizeWindow(int width, int height, bool center) {
    p->threadData->rqWindowAdjust.wait();
    p->checkResize();
    
    if (width == p->winSize.x / p->backingScaleFactor &&
        height == p->winSize.y / p->backingScaleFactor)
            return;

    shState->eThread().requestWindowResize(width, height);
    
    if (center)
        this->center();
}

bool Graphics::updateMovieInput(Movie *movie) {
    return  p->threadData->rqTerm || p->threadData->rqReset;
}

void Graphics::playMovie(const char *filename, int volume_, bool skippable) {
    if (shState->config().enableHires) {
        Debug() << "BUG: High-res Graphics playMovie not implemented";
    }

    Movie *movie = new Movie(skippable);
    MovieOpenHandler handler(movie->srcOps);
    shState->fileSystem().openRead(handler, filename);
    float volume = volume_ * 0.01f;
    
    if (movie->preparePlayback()) {        
        Sprite movieSprite;
        
        // Currently this stretches to fit the screen. VX Ace behavior is to center it and let the edges run off
        movieSprite.setBitmap(movie->videoBitmap);
        double ratio = std::min((double)width() / movie->video->width, (double)height() / movie->video->height);
        movieSprite.setZoomX(ratio);
        movieSprite.setZoomY(ratio);
        movieSprite.setX((width() / 2) - (movie->video->width * ratio / 2));
        movieSprite.setY((height() / 2) - (movie->video->height * ratio / 2));
        
        Sprite letterboxSprite;
        Bitmap letterbox(width(), height());
        letterbox.fillRect(0, 0, width(), height(), Vec4(0,0,0,255));
        letterboxSprite.setBitmap(&letterbox);
        
        letterboxSprite.setZ(4999);
        movieSprite.setZ(5001);
        
        movie->play(volume);
    }
    
    delete movie;
}

void Graphics::screenshot(const char *filename) {
    p->threadData->rqWindowAdjust.wait();
    Bitmap *ss = snapToBitmap();
    ss->saveToFile(filename);
    ss->dispose();
    delete ss;
}

DEF_ATTR_RD_SIMPLE(Graphics, Brightness, int, p->brightness)

void Graphics::setBrightness(int value) {
    value = clamp(value, 0, 255);
    
    if (p->brightness == value)
        return;
    
    p->brightness = value;
    p->screen.setBrightness(value / 255.0);
}

void Graphics::reset() {
    /* Dispose all live Disposables */
    IntruListLink<Disposable> *iter;
    
    for (iter = p->dispList.begin(); iter != p->dispList.end();
         iter = iter->next) {
        iter->data->dispose();
    }
    
    p->dispList.clear();
    
    /* Reset attributes (frame count not included) */
    p->fpsLimiter.resetFrameAdjust();
    p->frozen = false;
    p->screen.getPP().clearBuffers();
    
    setFrameRate(DEF_FRAMERATE);
    setBrightness(255);
    
    // Always update at least once to clear the screen
    if (p->threadData->rqResetFinish)
        update();
    else
        repaintWait(p->threadData->rqResetFinish, false);
    p->threadData->rqReset.clear();
}

void Graphics::center() {
    p->threadData->rqWindowAdjust.wait();
    if (getFullscreen())
        return;
    
    p->threadData->ethread->requestWindowCenter();
}

bool Graphics::getFullscreen() const {
    return p->threadData->ethread->getFullscreen();
}

void Graphics::setFullscreen(bool value) {
    p->threadData->ethread->requestFullscreenMode(value);
}

bool Graphics::getShowCursor() const {
    return p->threadData->ethread->getShowCursor();
}

void Graphics::setShowCursor(bool value) {
    p->threadData->ethread->requestShowCursor(value);
}

bool Graphics::getFixedAspectRatio() const
{
    // It's a bit hacky to expose config values as a Graphics
    // attribute, but there's really no point in state duplication
    return shState->config().fixedAspectRatio;
}

void Graphics::setFixedAspectRatio(bool value)
{
    shState->config().fixedAspectRatio = value;
    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);
    p->findHighestIntegerScale();
    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);
    p->updateScreenResoRatio(p->threadData);
}

int Graphics::getSmoothScaling() const
{
    // Same deal as with fixed aspect ratio
    return shState->config().smoothScaling;
}

void Graphics::setSmoothScaling(int value)
{
    shState->config().smoothScaling = value;
}

bool Graphics::getIntegerScaling() const
{
    return p->integerScaleActive;
}

void Graphics::setIntegerScaling(bool value)
{
    p->integerScaleActive = value;
    p->findHighestIntegerScale();
    p->rebuildIntegerScaleBuffer();
    
    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);
    p->updateScreenResoRatio(p->threadData);
}

bool Graphics::getLastMileScaling() const
{
    return p->integerLastMileScaling;
}

void Graphics::setLastMileScaling(bool value)
{
    p->integerLastMileScaling = value;
    p->recalculateScreenSize(p->threadData->config.fixedAspectRatio);
    p->updateScreenResoRatio(p->threadData);
}

bool Graphics::getThreadsafe() const
{
    return p->multithreadedMode;
}

void Graphics::setThreadsafe(bool value)
{
    p->multithreadedMode = value;
}

double Graphics::getScale() const {
    p->checkResize();
    return (double)(p->winSize.y / p->backingScaleFactor) / p->scRes.y;
    
}

void Graphics::setScale(double factor) {
    p->threadData->rqWindowAdjust.wait();
    factor = clamp(factor, 0.5, 4.0);
    
    if (factor == getScale())
        return;
    
    int widthpx = p->scRes.x * factor;
    int heightpx = p->scRes.y * factor;
    
    shState->eThread().requestWindowResize(widthpx, heightpx);
}

bool Graphics::getFrameskip() const { return p->useFrameSkip; }

void Graphics::setFrameskip(bool value) { p->useFrameSkip = value; }

Scene *Graphics::getScreen() const { return &p->screen; }

void Graphics::repaintWait(const AtomicFlag &exitCond, bool checkReset) {
    if (exitCond)
        return;
    
    /* Repaint the screen with the last good frame we drew */
    TEXFBO &lastFrame = p->screen.getPP().frontBuffer();

    int scaleIsSpecial = GLMeta::blitScaleIsSpecial(p->integerScaleBuffer, false, IntRect(0, 0, p->scSize.x, p->scSize.y), lastFrame, IntRect(0, 0, p->scRes.x, p->scRes.y));

    GLMeta::blitBeginScreen(p->winSize, scaleIsSpecial);
    GLMeta::blitSource(lastFrame, scaleIsSpecial);
    
    while (!exitCond) {
        shState->checkShutdown();
        
        if (checkReset)
            shState->checkReset();
        
        FBO::clear();
        p->metaBlitBufferFlippedScaled(scaleIsSpecial);
        SDL_GL_SwapWindow(p->threadData->window);
        p->fpsLimiter.delay();
        
        p->threadData->ethread->notifyFrame();
    }
    
    GLMeta::blitEnd();
}

void Graphics::lock(bool force) {
    p->setLock(force);
}

void Graphics::unlock(bool force) {
    p->releaseLock(force);
}

void Graphics::addDisposable(Disposable *d) { p->dispList.append(d->link); }

void Graphics::remDisposable(Disposable *d) { p->dispList.remove(d->link); }

#undef GRAPHICS_THREAD_LOCK
