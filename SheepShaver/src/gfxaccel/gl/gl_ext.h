/*
 *  gl_ext.h - Minimal OpenGL extension entry points for FBO on desktop
 *
 *	(C) 2026 RandoOnSteam (battlemageloveryt@gmail.com)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */
#ifndef GFXACCEL_GL_EXT_H
#define GFXACCEL_GL_EXT_H

#include <SDL.h>
#include <SDL_opengl.h>

static inline void gfx_gl_drain_errors(void)
{
	while (glGetError() != GL_NO_ERROR) {
	}
}

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER 0x8D41
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#endif
#ifndef GL_UNSIGNED_INT_8_8_8_8
#define GL_UNSIGNED_INT_8_8_8_8 0x8035
#endif
#ifndef GL_UNSIGNED_INT_8_8_8_8_REV
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#endif

typedef void (APIENTRY *GFXPFNGLGENFRAMEBUFFERSPROC)(GLsizei, GLuint *);
typedef void (APIENTRY *GFXPFNGLDELETEFRAMEBUFFERSPROC)(GLsizei, const GLuint *);
typedef void (APIENTRY *GFXPFNGLBINDFRAMEBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *GFXPFNGLFRAMEBUFFERTEXTURE2DPROC)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (APIENTRY *GFXPFNGLGENRENDERBUFFERSPROC)(GLsizei, GLuint *);
typedef void (APIENTRY *GFXPFNGLDELETERENDERBUFFERSPROC)(GLsizei, const GLuint *);
typedef void (APIENTRY *GFXPFNGLBINDRENDERBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *GFXPFNGLRENDERBUFFERSTORAGEPROC)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (APIENTRY *GFXPFNGLFRAMEBUFFERRENDERBUFFERPROC)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (APIENTRY *GFXPFNGLCHECKFRAMEBUFFERSTATUSPROC)(GLenum);
typedef void (APIENTRY *GFXPFNGLACTIVETEXTUREPROC)(GLenum);
typedef void (APIENTRY *GFXPFNGLMULTITEXCOORD2FPROC)(GLenum, GLfloat, GLfloat);
typedef void (APIENTRY *GFXPFNGLMULTITEXCOORD4FPROC)(GLenum, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (APIENTRY *GFXPFNGLSECONDARYCOLOR3FPROC)(GLfloat, GLfloat, GLfloat);
typedef void (APIENTRY *GFXPFNGLBLENDFUNCSEPARATEPROC)(GLenum, GLenum, GLenum, GLenum);
typedef void (APIENTRY *GFXPFNGLFOGCOORDFPROC)(GLfloat);
typedef void (APIENTRY *GFXPFNGLWINDOWPOS2IPROC)(GLint, GLint);

#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_TEXTURE1
#define GL_TEXTURE1 0x84C1
#endif
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#endif
#ifndef GL_COMBINE_RGB
#define GL_COMBINE_RGB 0x8571
#endif
#ifndef GL_COMBINE_ALPHA
#define GL_COMBINE_ALPHA 0x8572
#endif
#ifndef GL_SOURCE0_RGB
#define GL_SOURCE0_RGB 0x8580
#endif
#ifndef GL_SOURCE1_RGB
#define GL_SOURCE1_RGB 0x8581
#endif
#ifndef GL_SOURCE2_RGB
#define GL_SOURCE2_RGB 0x8582
#endif
#ifndef GL_SOURCE0_ALPHA
#define GL_SOURCE0_ALPHA 0x8588
#endif
#ifndef GL_OPERAND0_RGB
#define GL_OPERAND0_RGB 0x8590
#endif
#ifndef GL_OPERAND1_RGB
#define GL_OPERAND1_RGB 0x8591
#endif
#ifndef GL_OPERAND2_RGB
#define GL_OPERAND2_RGB 0x8592
#endif
#ifndef GL_OPERAND0_ALPHA
#define GL_OPERAND0_ALPHA 0x8598
#endif
#ifndef GL_PREVIOUS
#define GL_PREVIOUS 0x8578
#endif
#ifndef GL_INTERPOLATE
#define GL_INTERPOLATE 0x8575
#endif
#ifndef GL_CONSTANT
#define GL_CONSTANT 0x8576
#endif
#ifndef GL_COLOR_SUM
#define GL_COLOR_SUM 0x8458
#endif
#ifndef GL_FOG_COORDINATE_SOURCE
#define GL_FOG_COORDINATE_SOURCE 0x8450
#endif
#ifndef GL_FOG_COORDINATE
#define GL_FOG_COORDINATE 0x8451
#endif

struct GfxGLExt {
	// A plain aggregate: the one instance lives in gfx_gl_ext() below with
	// static storage duration, so every member starts zeroed.
	GFXPFNGLGENFRAMEBUFFERSPROC GenFramebuffers;
	GFXPFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers;
	GFXPFNGLBINDFRAMEBUFFERPROC BindFramebuffer;
	GFXPFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D;
	GFXPFNGLGENRENDERBUFFERSPROC GenRenderbuffers;
	GFXPFNGLDELETERENDERBUFFERSPROC DeleteRenderbuffers;
	GFXPFNGLBINDRENDERBUFFERPROC BindRenderbuffer;
	GFXPFNGLRENDERBUFFERSTORAGEPROC RenderbufferStorage;
	GFXPFNGLFRAMEBUFFERRENDERBUFFERPROC FramebufferRenderbuffer;
	GFXPFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus;
	GFXPFNGLACTIVETEXTUREPROC ActiveTexture;
	GFXPFNGLMULTITEXCOORD2FPROC MultiTexCoord2f;
	GFXPFNGLMULTITEXCOORD4FPROC MultiTexCoord4f;
	GFXPFNGLSECONDARYCOLOR3FPROC SecondaryColor3f;
	GFXPFNGLBLENDFUNCSEPARATEPROC BlendFuncSeparate;
	GFXPFNGLFOGCOORDFPROC FogCoordf;
	GFXPFNGLWINDOWPOS2IPROC WindowPos2i;
	bool fbo;
	bool multitex;
};

void GfxGLExtLoad(GfxGLExt &e);

inline bool &gfx_gl_ext_loaded_flag()
{
	static bool loaded = false;
	return loaded;
}

inline void gfx_gl_ext_reset()
{
	gfx_gl_ext_loaded_flag() = false;
}

inline GfxGLExt &gfx_gl_ext()
{
	static GfxGLExt e;
	bool &loaded = gfx_gl_ext_loaded_flag();
	if (!loaded) {
		loaded = true;
		GfxGLExtLoad(e);
	}
	return e;
}

static inline void gfx_gl_reset_2d_blit_state(void)
{
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.multitex && ext.ActiveTexture) {
		ext.ActiveTexture(GL_TEXTURE1);
		glDisable(GL_TEXTURE_2D);
		ext.ActiveTexture(GL_TEXTURE0);
	}
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_FOG);
	glDisable(GL_CULL_FACE);
	glDisable(GL_LIGHTING);
	glDisable(GL_COLOR_SUM);
	glDisable(GL_BLEND);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

#endif
