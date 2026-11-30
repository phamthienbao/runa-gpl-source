/*
** gl-util.h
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

#ifndef GLUTIL_H
#define GLUTIL_H

#include "gl-fun.h"
#include "etc-internal.h"
#include "sharedstate.h"
#include "config.h"
#include "exception.h"
#include "debugwriter.h"

#include <cstdio>

/* Struct wrapping GLuint for some light type safety */
#define DEF_GL_ID \
struct ID \
{ \
	GLuint gl; \
	explicit ID(GLuint gl = 0)  \
	    : gl(gl)  \
	{}  \
	ID &operator=(const ID &o)  \
	{  \
		gl = o.gl;  \
		return *this; \
	}  \
	bool operator==(const ID &o) const  \
	{  \
		return gl == o.gl;  \
	}  \
	bool operator!=(const ID &o) const \
	{ \
		return !(*this == o); \
	} \
};

/* 2D Texture */
namespace TEX
{
	DEF_GL_ID

	/* Runa: H7 (XP perf audit 2026-07-23) -- see patch #37 in
	 * build-mkxpz.sh. Tracks the last GLuint bound via bind() below
	 * so a redundant glBindTexture can be elided. Defined in
	 * gl-meta.cpp (patch #38), alongside FBO::boundFramebufferID. */
	extern ID boundTextureID;

	inline ID gen()
	{
		ID id;
		gl.GenTextures(1, &id.gl);

		return id;
	}

	static inline void del(ID id)
	{
		if (boundTextureID == id)
			boundTextureID = ID(0);

		gl.DeleteTextures(1, &id.gl);
	}

	static inline void bind(ID id)
	{
		if (boundTextureID == id)
			return;

		boundTextureID = id;
		gl.BindTexture(GL_TEXTURE_2D, id.gl);
	}

	static inline void unbind()
	{
		bind(ID(0));
	}

	/* Runa: patch #55 (build 312) added glGetError() checks to the two calls
	 * below, because neither reported a driver-level failure -- a texture left
	 * with undefined/black content was indistinguishable from a correctly
	 * rendered black image (Super Danganronpa Another 2 investigation; that
	 * game's real bug turned out to be NFD filename lookup, so this check has
	 * never yet identified an actual texture failure).
	 *
	 * RUNA-537: as written it was a landmine. glGetError() returns the FIRST
	 * error flagged since it was last called, and these two functions are the
	 * ONLY glGetError() callers in the entire engine -- so a flag raised by any
	 * failing GL call anywhere sat in the queue until the next texture upload
	 * or allocation, which then reported it as its own and threw. Vinemon died
	 * on Bitmap#clone inside Elite Battle's capture animation with "Texture
	 * allocation failed (90x90, GL error 0x501)": a level-0 90x90
	 * RGBA/GL_UNSIGNED_BYTE glTexImage2D with maxTexSize 16384 has no legal way
	 * to raise GL_INVALID_VALUE, so that error was never this call's.
	 *
	 * Two changes. Drain the queue first, so the check can only ever report
	 * what its own call produced. And log rather than throw -- a diagnostic
	 * must not be the thing that kills the game. The mega-surface rescues this
	 * leaned on (Sprite#bitmap=/Plane#bitmap=/Bitmap#initialize in
	 * ios/Runner/mkxpz_bridge.mm) never covered Bitmap#clone, Window's
	 * baseTex, Graphics' render targets or TexPool, so each of those was an
	 * unguarded fatal path. Mega-surface rejection throws from bitmap.cpp and
	 * is unaffected by this.
	 *
	 * uploadSubImage stays unchecked deliberately: it runs per blt and a
	 * glGetError() there is a pipeline flush on the hot path. It is also the
	 * likeliest source of a stray GL_INVALID_VALUE (a bad rect), which is
	 * exactly why the drain has to exist. */
	static inline void drainGLErrors()
	{
		/* Bounded: glGetError() clears one flag per call and a conformant
		 * driver runs dry immediately, but never spin on a broken one. */
		for (int i = 0; i < 16 && gl.GetError() != GL_NO_ERROR; ++i) {}
	}

	static inline void logGLError(const char *what, GLsizei width, GLsizei height)
	{
		GLenum err = gl.GetError();
		if (err == GL_NO_ERROR)
			return;

		char msg[128];
		snprintf(msg, sizeof(msg),
		         "Runa/RUNA-537: texture %s reported GL error 0x%x at %dx%d -- ignored",
		         what, err, width, height);
		Debug() << msg;
	}

	static inline void uploadImage(GLsizei width, GLsizei height, const void *data, GLenum format)
	{
		drainGLErrors();
		gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, format, GL_UNSIGNED_BYTE, data);
		logGLError("upload", width, height);
	}

	static inline void uploadSubImage(GLint x, GLint y, GLsizei width, GLsizei height, const void *data, GLenum format)
	{
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, format, GL_UNSIGNED_BYTE, data);
	}

	static inline void allocEmpty(GLsizei width, GLsizei height)
	{
		drainGLErrors();
		gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
		logGLError("allocation", width, height);
	}

	static inline void setRepeat(bool mode)
	{
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, mode ? GL_REPEAT : GL_CLAMP_TO_EDGE);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, mode ? GL_REPEAT : GL_CLAMP_TO_EDGE);
	}

	static inline void setSmooth(bool mode)
	{
		if (mode && shState->config().smoothScalingMipmaps) {
			gl.GenerateMipmap(GL_TEXTURE_2D);
			gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		} else {
			gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mode ? GL_LINEAR : GL_NEAREST);
		}

		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mode ? GL_LINEAR : GL_NEAREST);
	}
}

/* Framebuffer Object */
namespace FBO
{
	DEF_GL_ID

	extern ID boundFramebufferID;

	inline ID gen()
	{
		ID id;
		gl.GenFramebuffers(1, &id.gl);

		return id;
	}

	static inline void del(ID id)
	{
		/* Runa: H7 (XP perf audit 2026-07-23) -- invalidate the
		 * bound-id cache so a deleted-and-reused GLuint can't
		 * produce a false "already bound" match in bind() below.
		 * Also matches real GL semantics: deleting the currently-
		 * bound framebuffer reverts the binding to 0 (the window-
		 * system-provided framebuffer). */
		if (boundFramebufferID == id)
			boundFramebufferID = ID(0);

		gl.DeleteFramebuffers(1, &id.gl);
	}

	static inline void bind(ID id)
	{
		/* Runa: H7 (XP perf audit 2026-07-23) -- elide the redundant
		 * glBindFramebuffer when this FBO is already bound -- see
		 * patch #37 in build-mkxpz.sh. */
		if (boundFramebufferID == id)
			return;

		boundFramebufferID = id;
		gl.BindFramebuffer(GL_FRAMEBUFFER, id.gl);
	}

	static inline void unbind()
	{
		bind(ID(0));
	}

	static inline void setTarget(TEX::ID target, unsigned colorAttach = 0)
	{
		gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + colorAttach, GL_TEXTURE_2D, target.gl, 0);
	}

	static inline void clear()
	{
		gl.Clear(GL_COLOR_BUFFER_BIT);
	}
}

template<GLenum target>
struct GenericBO
{
	DEF_GL_ID

	static inline ID gen()
	{
		ID id;
		gl.GenBuffers(1, &id.gl);

		return id;
	}

	static inline void del(ID id)
	{
		gl.DeleteBuffers(1, &id.gl);
	}

	static inline void bind(ID id)
	{
		gl.BindBuffer(target, id.gl);
	}

	static inline void unbind()
	{
		bind(ID(0));
	}

	static inline void uploadData(GLsizeiptr size, const GLvoid *data, GLenum usage = GL_STATIC_DRAW)
	{
		gl.BufferData(target, size, data, usage);
	}

	static inline void uploadSubData(GLintptr offset, GLsizeiptr size, const GLvoid *data)
	{
		gl.BufferSubData(target, offset, size, data);
	}

	static inline void allocEmpty(GLsizeiptr size, GLenum usage = GL_STATIC_DRAW)
	{
		uploadData(size, 0, usage);
	}
};

/* Vertex Buffer Object */
typedef struct GenericBO<GL_ARRAY_BUFFER> VBO;

/* Index Buffer Object */
typedef struct GenericBO<GL_ELEMENT_ARRAY_BUFFER> IBO;

#undef DEF_GL_ID

/* Convenience struct wrapping a framebuffer
 * and a 2D texture as its target */
struct TEXFBO
{
	TEX::ID tex;
	FBO::ID fbo;
	int width, height;

	TEXFBO *selfHires;

	TEXFBO()
	    : tex(0), fbo(0), width(0), height(0), selfHires(nullptr)
	{}

	bool operator==(const TEXFBO &other) const
	{
		return (tex == other.tex) && (fbo == other.fbo);
	}

	static inline void init(TEXFBO &obj)
	{
		obj.tex = TEX::gen();
		obj.fbo = FBO::gen();
		TEX::bind(obj.tex);
		TEX::setRepeat(false);
		TEX::setSmooth(false);
	}

	static inline void allocEmpty(TEXFBO &obj, int width, int height)
	{
		TEX::bind(obj.tex);
		TEX::allocEmpty(width, height);
		obj.width = width;
		obj.height = height;
	}

	static inline void linkFBO(TEXFBO &obj)
	{
		FBO::bind(obj.fbo);
		FBO::setTarget(obj.tex);
	}

	static inline void fini(TEXFBO &obj)
	{
		FBO::del(obj.fbo);
		TEX::del(obj.tex);
	}

	static inline void clear(TEXFBO &obj)
	{
		obj.tex = TEX::ID(0);
		obj.fbo = FBO::ID(0);
		obj.width = obj.height = 0;
	}
};

#endif // GLUTIL_H
