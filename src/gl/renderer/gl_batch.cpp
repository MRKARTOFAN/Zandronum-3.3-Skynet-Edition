/*
** gl_batch.cpp
** Combines primitives with the same render state into a single draw call
**
**---------------------------------------------------------------------------
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
** 4. When not used as part of GZDoom or a GZDoom derivative, this code will be
**    covered by the terms of the GNU Lesser General Public License as published
**    by the Free Software Foundation; either version 2.1 of the License, or (at
**    your option) any later version.
** 5. Full disclosure of the entire project's source code, except for third
**    party libraries is mandatory. (NOTE: This clause is non-negotiable!)
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
*/

#include "gl/system/gl_system.h"
#include "gl/system/gl_interface.h"
#include "gl/data/gl_vertexbuffer.h"
#include "gl/renderer/gl_batch.h"
#include "gl/renderer/gl_renderer.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/shaders/gl_shader.h"

// This can be turned off in case there are problems with a driver.
CVAR(Bool, gl_batching, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

FRenderBatch gl_Batch;

// Statistics
int batch_drawcalls, batch_primitives;

#define BVO ((FBatchVertex*)NULL)

//==========================================================================
//
//
//
//==========================================================================

FRenderBatch::FRenderBatch()
{
	mActive = mArraysBound = false;
	mVertexBuffer = mIndexBuffer = 0;
	mVertexPos = mIndexPos = 0;
	mVertexCount = mIndexCount = 0;
	mPrimType = 0;
	mPrimStart = 0;

	memset(&mCurrent, 0, sizeof(mCurrent));
	mCurrent.color[0] = mCurrent.color[1] = mCurrent.color[2] = mCurrent.color[3] = 1.f;

	// These are the same values as in OpenGLFrameBuffer::InitializeState.
	mBlend.SrcBlend = GL_SRC_ALPHA;
	mBlend.DstBlend = GL_ONE_MINUS_SRC_ALPHA;
	mBlend.BlendEquation = GL_FUNC_ADD;
	mBlend.AlphaFunc = GL_GEQUAL;
	mBlend.AlphaThreshold = 0.5f;
	mBlend.AlphaTest = true;
	mAppliedBlend = mBlend;
}

//==========================================================================
//
// Both buffers are written to from start to end. Once the end is reached
// they get replaced by new ones so that it's never necessary to wait until
// the driver is done with the old contents.
//
//==========================================================================

void FRenderBatch::CreateBuffers()
{
	mActive = mArraysBound = false;
	mVertexCount = mIndexCount = 0;
	mVertexBuffer = mIndexBuffer = 0;

	// The attributes for fog and light only exist in the shaders for shader model 4.
	if (gl.shadermodel == 4 && (gl.flags & RFL_VBO))
	{
		glGenBuffers(1, &mVertexBuffer);
		glGenBuffers(1, &mIndexBuffer);
		// Allocate the buffers before they are used for the first time.
		mVertexPos = VERTEX_BUFFER_SIZE;
		mIndexPos = INDEX_BUFFER_SIZE;
	}
}

void FRenderBatch::DeleteBuffers()
{
	if (mVertexBuffer != 0) glDeleteBuffers(1, &mVertexBuffer);
	if (mIndexBuffer != 0) glDeleteBuffers(1, &mIndexBuffer);
	mVertexBuffer = mIndexBuffer = 0;
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::Begin()
{
	if (gl_batching && mVertexBuffer != 0 && mIndexBuffer != 0)
	{
		Resume();
	}
}

void FRenderBatch::Resume()
{
	mActive = true;
	// Uniforms and the active shader may have been changed by somebody else.
	gl_RenderState.InvalidateBatchState();
}

//==========================================================================
//
// Draws everything that's left and makes sure that OpenGL's state is what
// the rest of the renderer expects it to be.
//
//==========================================================================

void FRenderBatch::End()
{
	if (!mActive) return;

	Flush();
	UnbindArrays();
	ApplyBlendState();
	mActive = false;

	// The current attributes are undefined after drawing with arrays enabled.
	glColor4fv(mCurrent.color);
	glVertexAttrib1f(VATTR_LIGHTLEVEL, mCurrent.lightlevel);
	glVertexAttrib4f(VATTR_FOGPARAMS, mCurrent.fogparams[0], mCurrent.fogparams[1], mCurrent.fogparams[2], 0);
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::ApplyBlendState()
{
	if (mBlend.SrcBlend != mAppliedBlend.SrcBlend || mBlend.DstBlend != mAppliedBlend.DstBlend)
	{
		glBlendFunc(mBlend.SrcBlend, mBlend.DstBlend);
	}
	if (mBlend.BlendEquation != mAppliedBlend.BlendEquation)
	{
		glBlendEquation(mBlend.BlendEquation);
	}
	if (mBlend.AlphaFunc != mAppliedBlend.AlphaFunc || mBlend.AlphaThreshold != mAppliedBlend.AlphaThreshold)
	{
		glAlphaFunc(mBlend.AlphaFunc, mBlend.AlphaThreshold);
	}
	if (mBlend.AlphaTest != mAppliedBlend.AlphaTest)
	{
		if (mBlend.AlphaTest) glEnable(GL_ALPHA_TEST);
		else glDisable(GL_ALPHA_TEST);
	}
	mAppliedBlend = mBlend;
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::BindArrays()
{
	if (mArraysBound) return;
	mArraysBound = true;

	glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);

	glVertexPointer(3, GL_FLOAT, sizeof(FBatchVertex), &BVO->x);
	glTexCoordPointer(2, GL_FLOAT, sizeof(FBatchVertex), &BVO->u);
	glColorPointer(4, GL_FLOAT, sizeof(FBatchVertex), &BVO->color);
	glVertexAttribPointer(VATTR_FOGPARAMS, 3, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->fogparams);
	glVertexAttribPointer(VATTR_LIGHTLEVEL, 1, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->lightlevel);
	glVertexAttribPointer(VATTR_GLOWDISTANCE, 2, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->glowdist);

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glEnableVertexAttribArray(VATTR_FOGPARAMS);
	glEnableVertexAttribArray(VATTR_LIGHTLEVEL);
	glEnableVertexAttribArray(VATTR_GLOWDISTANCE);
}

void FRenderBatch::UnbindArrays()
{
	if (!mArraysBound) return;
	mArraysBound = false;

	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableVertexAttribArray(VATTR_FOGPARAMS);
	glDisableVertexAttribArray(VATTR_LIGHTLEVEL);
	glDisableVertexAttribArray(VATTR_GLOWDISTANCE);

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

	// This is expected to be active all the time if it's being used.
	GLRenderer->mVBO->BindVBO();
}

//==========================================================================
//
//
//
//==========================================================================

void FRenderBatch::Upload(unsigned int target, unsigned int offset, unsigned int size, const void *data)
{
	if (gl.flags & RFL_MAP_BUFFER_RANGE)
	{
		// This part of the buffer has never been used, so there's no need to synchronize.
		void *map = glMapBufferRange(target, offset, size, GL_MAP_WRITE_BIT|GL_MAP_INVALIDATE_RANGE_BIT|GL_MAP_UNSYNCHRONIZED_BIT);
		if (map != NULL)
		{
			memcpy(map, data, size);
			glUnmapBuffer(target);
			return;
		}
	}
	glBufferSubData(target, offset, size, data);
}

//==========================================================================
//
// Draw the collected primitives.
//
//==========================================================================

void FRenderBatch::DoFlush()
{
	const unsigned int vertexsize = mVertexCount * sizeof(FBatchVertex);
	const unsigned int indexsize = mIndexCount * sizeof(unsigned int);

	BindArrays();

	if (mVertexPos + vertexsize > VERTEX_BUFFER_SIZE)
	{
		glBufferData(GL_ARRAY_BUFFER, VERTEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		mVertexPos = 0;
	}
	if (mIndexPos + indexsize > INDEX_BUFFER_SIZE)
	{
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		mIndexPos = 0;
	}

	// The vertex position is always a multiple of the vertex size.
	const unsigned int firstvertex = mVertexPos / sizeof(FBatchVertex);
	for (unsigned int i = 0; i < mIndexCount; i++)
	{
		mIndices[i] += firstvertex;
	}

	Upload(GL_ARRAY_BUFFER, mVertexPos, vertexsize, &mVertices[0]);
	Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, indexsize, &mIndices[0]);
	glDrawElements(GL_TRIANGLES, mIndexCount, GL_UNSIGNED_INT, (const char *)NULL + mIndexPos);

	mVertexPos += vertexsize;
	mIndexPos += indexsize;
	mVertexCount = mIndexCount = 0;
	batch_drawcalls++;
}

//==========================================================================
//
// Vertex attributes
//
//==========================================================================

void FRenderBatch::Color(float r, float g, float b, float a)
{
	mCurrent.color[0] = r;
	mCurrent.color[1] = g;
	mCurrent.color[2] = b;
	mCurrent.color[3] = a;
	if (!mActive) glColor4f(r, g, b, a);
}

void FRenderBatch::LightLevel(float light)
{
	mCurrent.lightlevel = light;
	if (!mActive) glVertexAttrib1f(VATTR_LIGHTLEVEL, light);
}

void FRenderBatch::FogParams(float factor, float dist, float density)
{
	mCurrent.fogparams[0] = factor;
	mCurrent.fogparams[1] = dist;
	mCurrent.fogparams[2] = density;
}

void FRenderBatch::GlowDistance(float top, float bottom)
{
	mCurrent.glowdist[0] = top;
	mCurrent.glowdist[1] = bottom;
	if (!mActive) glVertexAttrib2f(VATTR_GLOWDISTANCE, top, bottom);
}

//==========================================================================
//
// Primitives
//
//==========================================================================

void FRenderBatch::GrowVertexArray()
{
	mVertices.Resize(mVertices.Size() == 0 ? 4096 : mVertices.Size() * 2);
}

void FRenderBatch::BeginPrimitive(int type)
{
	if (!mActive)
	{
		glBegin(type);
		return;
	}

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}
	mPrimType = type;
	mPrimStart = mVertexCount;
}

void FRenderBatch::EndPrimitive()
{
	if (!mActive)
	{
		glEnd();
		return;
	}

	const unsigned int count = mVertexCount - mPrimStart;
	if (count < 3)
	{
		mVertexCount = mPrimStart;
		return;
	}

	const unsigned int needed = (count - 2) * 3;
	if (mIndexCount + needed > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + needed));

	unsigned int *index = &mIndices[mIndexCount];
	if (mPrimType == GL_TRIANGLE_STRIP)
	{
		for (unsigned int i = 2; i < count; i++)
		{
			// Every second triangle must be flipped to preserve the orientation
			*index++ = mPrimStart + i - 2 + (i & 1);
			*index++ = mPrimStart + i - 1 - (i & 1);
			*index++ = mPrimStart + i;
		}
	}
	else
	{
		for (unsigned int i = 2; i < count; i++)
		{
			*index++ = mPrimStart;
			*index++ = mPrimStart + i - 1;
			*index++ = mPrimStart + i;
		}
	}
	mIndexCount += needed;
	batch_primitives++;

	if (mVertexCount >= MAX_BATCH_VERTICES) DoFlush();
}

//==========================================================================
//
// Render state
//
//==========================================================================

bool FRenderBatch::BlendFunc(int src, int dst)
{
	mBlend.SrcBlend = src;
	mBlend.DstBlend = dst;
	if (mActive) return true;
	mAppliedBlend.SrcBlend = src;
	mAppliedBlend.DstBlend = dst;
	return false;
}

bool FRenderBatch::BlendEquation(int eq)
{
	mBlend.BlendEquation = eq;
	if (mActive) return true;
	mAppliedBlend.BlendEquation = eq;
	return false;
}

bool FRenderBatch::AlphaFunc(int func, float threshold)
{
	mBlend.AlphaFunc = func;
	mBlend.AlphaThreshold = threshold;
	if (mActive) return true;
	mAppliedBlend.AlphaFunc = func;
	mAppliedBlend.AlphaThreshold = threshold;
	return false;
}

bool FRenderBatch::EnableAlphaTest(bool on)
{
	mBlend.AlphaTest = on;
	if (mActive) return true;
	mAppliedBlend.AlphaTest = on;
	return false;
}
