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
#include "gl/dynlights/gl_lightbuffer.h"

// This can be turned off in case there are problems with a driver.
CVAR(Bool, gl_batching, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

FRenderBatch gl_Batch;

// Statistics
int batch_drawcalls, batch_primitives, batch_cached;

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
	mBatchBase = 0;
	mGeneration = 1;
	mCacheSlot = NULL;
	mAttrKeyValid = false;
	mLastKeyValid = false;
	mLastType = 0;
	mGroupSlot = NULL;
	mGroupStartIndex = mGroupGeneration = mGroupFlushCount = mFlushCount = 0;
	mStaticVertexBuffer = mStaticIndexBuffer = 0;
	mStaticVertexCapacity = mStaticIndexCapacity = mStaticVertexUsed = mStaticIndexUsed = 0;
	mStaticWanted = 0;
	mStaticGeneration = 1;
	mStaticResetPending = false;
	mStaticCapture = NULL;
	mStaticStartVertex = mStaticStartIndex = mStaticFlushCount = mStaticCacheGeneration = 0;

	memset(&mCurrent, 0, sizeof(mCurrent));
	mCurrent.color[0] = mCurrent.color[1] = mCurrent.color[2] = mCurrent.color[3] = 1.f;
	mCurrent.lightindex = -1.f;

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
	mCacheSlot = NULL;
	InvalidateCache();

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
	if (mStaticVertexBuffer != 0) glDeleteBuffers(1, &mStaticVertexBuffer);
	if (mStaticIndexBuffer != 0) glDeleteBuffers(1, &mStaticIndexBuffer);
	mStaticVertexBuffer = mStaticIndexBuffer = 0;
	mStaticVertexCapacity = mStaticIndexCapacity = mStaticVertexUsed = mStaticIndexUsed = 0;
	if (++mStaticGeneration == 0) mStaticGeneration = 1;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();
	mStaticResetPending = true;	// the buffers must be created again
	InvalidateCache();
}

//==========================================================================
//
// Geometry cache
//
//==========================================================================

void FRenderBatch::InvalidateCache()
{
	if (++mGeneration == 0) mGeneration = 1;
	mGroupIndices.Clear();
}

//==========================================================================
//
// The new vertices of a batch get absolute indices so that cached and new
// primitives can be mixed. So there must be enough space left for them before
// the first one is added. If the buffer is full, everything in it is thrown
// away and the cache starts over.
//
//==========================================================================

void FRenderBatch::PrepareVertexSpace()
{
	if (mVertexPos + RESERVED_VERTICES * sizeof(FBatchVertex) > VERTEX_BUFFER_SIZE)
	{
		// Cached primitives in this batch use the old buffer contents.
		if (mIndexCount > 0) DoFlush();
		BindArrays();
		glBufferData(GL_ARRAY_BUFFER, VERTEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		mVertexPos = 0;
		InvalidateCache();
	}
	mBatchBase = mVertexPos / sizeof(FBatchVertex);
}

void FRenderBatch::AddIndices(unsigned int first, unsigned int count)
{
	const unsigned int needed = (count - 2) * 3;
	if (mIndexCount + needed > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + needed));

	unsigned int *index = &mIndices[mIndexCount];
	if (mPrimType == GL_TRIANGLE_STRIP)
	{
		for (unsigned int i = 2; i < count; i++)
		{
			// Every second triangle must be flipped to preserve the orientation
			*index++ = first + i - 2 + (i & 1);
			*index++ = first + i - 1 - (i & 1);
			*index++ = first + i;
		}
	}
	else
	{
		for (unsigned int i = 2; i < count; i++)
		{
			*index++ = first;
			*index++ = first + i - 1;
			*index++ = first + i;
		}
	}
	mIndexCount += needed;
	batch_primitives++;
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
	glVertexAttrib1f(VATTR_LIGHTINDEX, mCurrent.lightindex);
	// Things drawn without the batch may use lights that haven't been sent yet.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();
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
	SetArrayPointers();

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glEnableVertexAttribArray(VATTR_FOGPARAMS);
	glEnableVertexAttribArray(VATTR_LIGHTLEVEL);
	glEnableVertexAttribArray(VATTR_GLOWDISTANCE);
	glEnableVertexAttribArray(VATTR_LIGHTINDEX);
}

// The pointers refer to the buffer that is bound to GL_ARRAY_BUFFER when they are set.
void FRenderBatch::SetArrayPointers()
{
	glVertexPointer(3, GL_FLOAT, sizeof(FBatchVertex), &BVO->x);
	glTexCoordPointer(2, GL_FLOAT, sizeof(FBatchVertex), &BVO->u);
	glColorPointer(4, GL_FLOAT, sizeof(FBatchVertex), &BVO->color);
	glVertexAttribPointer(VATTR_FOGPARAMS, 3, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->fogparams);
	glVertexAttribPointer(VATTR_LIGHTLEVEL, 1, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->lightlevel);
	glVertexAttribPointer(VATTR_GLOWDISTANCE, 2, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->glowdist);
	glVertexAttribPointer(VATTR_LIGHTINDEX, 1, GL_FLOAT, GL_FALSE, sizeof(FBatchVertex), &BVO->lightindex);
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
	glDisableVertexAttribArray(VATTR_LIGHTINDEX);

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
	if (mIndexCount > 0) DoFlushStream();
	if (mStaticCounts.Size() > 0) DrawStatic();
}

void FRenderBatch::DoFlushStream()
{
	const unsigned int vertexsize = mVertexCount * sizeof(FBatchVertex);
	const unsigned int indexsize = mIndexCount * sizeof(unsigned int);

	mFlushCount++;
	BindArrays();

	if (mIndexPos + indexsize > INDEX_BUFFER_SIZE)
	{
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		mIndexPos = 0;
	}

	// The indices are already absolute. PrepareVertexSpace made sure that the
	// new vertices fit at mVertexPos, which is where mBatchBase points to.
	if (vertexsize > 0) Upload(GL_ARRAY_BUFFER, mVertexPos, vertexsize, &mVertices[0]);
	Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, indexsize, &mIndices[0]);
	// The lights these primitives use must be in the GL buffer.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();
	glDrawElements(GL_TRIANGLES, mIndexCount, GL_UNSIGNED_INT, (const char *)NULL + mIndexPos);

	mVertexPos += vertexsize;
	mIndexPos += indexsize;
	mVertexCount = mIndexCount = 0;
	batch_drawcalls++;
}

enum { GROUP_TYPE = 0x7fffffff };	// not a real primitive type, keeps the keys apart

//==========================================================================
//
// Static floors and ceilings (see gl_batch.h)
//
//==========================================================================

CVAR(Bool, gl_staticflats, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
extern long gl_frameCount;

enum
{
	STATIC_STABLE_FRAMES = 30,			// how long a changed plane must stay the same before it's stored again
	STATIC_MAX_VERTICES = 1024*1024,	// 64 MB
	STATIC_MAX_RANGES = 32,				// more than this many and the indices are sent instead
};

void FRenderBatch::ResetStatic(unsigned int vertices)
{
	// The GL buffers are only touched when the next frame is drawn.
	mStaticWanted = MIN<unsigned int>(MAX<unsigned int>(vertices, 16384), STATIC_MAX_VERTICES);
	mStaticResetPending = true;
	if (++mStaticGeneration == 0) mStaticGeneration = 1;
	mStaticCapture = NULL;
}

void FRenderBatch::PrepareStatic()
{
	mStaticResetPending = false;
	mStaticVertexUsed = mStaticIndexUsed = 0;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();
	mStaticNewVertices.Clear();
	mStaticNewIndices.Clear();
	mStaticVertexUploads.Clear();
	mStaticIndexUploads.Clear();
	mStaticIndexCopy.Clear();

	// Every triangle fan of n vertices needs (n-2)*3 indices, so 3 per vertex is enough.
	const unsigned int vertices = mStaticWanted;
	const unsigned int indices = vertices * 3;
	if (mStaticVertexBuffer == 0) glGenBuffers(1, &mStaticVertexBuffer);
	if (mStaticIndexBuffer == 0) glGenBuffers(1, &mStaticIndexBuffer);
	if (vertices != mStaticVertexCapacity)
	{
		glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
		glBufferData(GL_ARRAY_BUFFER, vertices * sizeof(FBatchVertex), NULL, GL_STATIC_DRAW);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices * sizeof(unsigned int), NULL, GL_STATIC_DRAW);
		mStaticVertexCapacity = vertices;
		mStaticIndexCapacity = indices;
		glBindBuffer(GL_ARRAY_BUFFER, mArraysBound ? mVertexBuffer : 0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mArraysBound ? mIndexBuffer : 0);
	}
}

int FRenderBatch::BeginStaticGroup(const FBatchKey &inkey, FBatchStaticSlot &slot)
{
	mStaticCapture = NULL;
	if (!mActive || !gl_staticflats || mVertexBuffer == 0 || mStaticWanted == 0) return STATIC_NONE;
	// The light buffer is filled per view, so its indices can't be stored.
	if (mCurrent.lightindex >= 0) return STATIC_NONE;
	if (mStaticResetPending) PrepareStatic();

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, GROUP_TYPE);
	if (slot.generation != mStaticGeneration)
	{
		// First time in this level: store it right away.
		memset(&slot, 0, sizeof(slot));
		slot.generation = mStaticGeneration;
		slot.seena = key.a;
		slot.seenb = key.b;
		slot.lastchange = gl_frameCount - STATIC_STABLE_FRAMES;
	}
	else if (slot.stored && slot.a == key.a && slot.b == key.b)
	{
		QueueStatic(slot);
		return STATIC_DRAWN;
	}
	else if (slot.seena != key.a || slot.seenb != key.b)
	{
		slot.seena = key.a;
		slot.seenb = key.b;
		slot.lastchange = gl_frameCount;
	}

	// Something that changes all the time stays in the streaming buffer.
	if (gl_frameCount - slot.lastchange < STATIC_STABLE_FRAMES) return STATIC_NONE;

	if (mVertexCount == 0) PrepareVertexSpace();
	mStaticCapture = &slot;
	mStaticKey = key;
	mStaticStartVertex = mVertexCount;
	mStaticStartIndex = mIndexCount;
	mStaticFlushCount = mFlushCount;
	mStaticCacheGeneration = mGeneration;
	return STATIC_RECORD;
}

void FRenderBatch::EndStaticGroup()
{
	FBatchStaticSlot *slot = mStaticCapture;
	mStaticCapture = NULL;
	if (slot == NULL) return;

	// If the batch was drawn in between, the primitives are already on the screen.
	if (mFlushCount != mStaticFlushCount || mGeneration != mStaticCacheGeneration ||
		mIndexCount <= mStaticStartIndex || mVertexCount <= mStaticStartVertex) return;

	const unsigned int vcount = mVertexCount - mStaticStartVertex;
	const unsigned int icount = mIndexCount - mStaticStartIndex;
	const bool moved = slot->vcount != vcount || slot->icount != icount;
	if (moved)
	{
		if (mStaticVertexUsed + vcount > mStaticVertexCapacity || mStaticIndexUsed + icount > mStaticIndexCapacity)
		{
			// Full. It stays in the streaming buffer.
			return;
		}
		slot->vfirst = mStaticVertexUsed;
		slot->vcount = vcount;
		slot->ifirst = mStaticIndexUsed;
		slot->icount = icount;
		mStaticVertexUsed += vcount;
		mStaticIndexUsed += icount;
	}

	{
		FBatchStaticUpload up = { slot->vfirst, vcount };
		const unsigned int first = mStaticNewVertices.Reserve(vcount);
		memcpy(&mStaticNewVertices[first], &mVertices[mStaticStartVertex], vcount * sizeof(FBatchVertex));
		mStaticVertexUploads.Push(up);
	}
	if (moved || !slot->stored)
	{
		// The indices of the streaming batch point to where the vertices would have gone there.
		FBatchStaticUpload up = { slot->ifirst, icount };
		const unsigned int base = mBatchBase + mStaticStartVertex;
		const unsigned int first = mStaticNewIndices.Reserve(icount);
		for (unsigned int i = 0; i < icount; i++) mStaticNewIndices[first + i] = mIndices[mStaticStartIndex + i] - base + slot->vfirst;
		mStaticIndexUploads.Push(up);
	}

	slot->a = mStaticKey.a;
	slot->b = mStaticKey.b;
	slot->stored = true;

	// Draw it from the static buffer, too.
	mVertexCount = mStaticStartVertex;
	mIndexCount = mStaticStartIndex;
	QueueStatic(*slot);
}

void FRenderBatch::QueueStatic(const FBatchStaticSlot &slot)
{
	const char *offset = (const char *)NULL + slot.ifirst * sizeof(unsigned int);
	const unsigned int last = mStaticCounts.Size() - 1;
	if (mStaticCounts.Size() > 0 && (const char *)mStaticOffsets[last] + mStaticCounts[last] * sizeof(unsigned int) == offset)
	{
		// Directly after the last one, e.g. both planes of a sector.
		mStaticCounts[last] += slot.icount;
	}
	else
	{
		mStaticCounts.Push(slot.icount);
		mStaticOffsets.Push(offset);
	}
	batch_primitives++;
	batch_cached++;
}

// Contiguous uploads become one.
template<class T> static void UploadRuns(unsigned int target, TArray<T> &data, TArray<FBatchStaticUpload> &uploads)
{
	unsigned int src = 0;
	for (unsigned int i = 0; i < uploads.Size(); )
	{
		const unsigned int dest = uploads[i].dest;
		unsigned int count = uploads[i].count;
		unsigned int j = i + 1;
		while (j < uploads.Size() && uploads[j].dest == dest + count)
		{
			count += uploads[j].count;
			j++;
		}
		glBufferSubData(target, dest * sizeof(T), count * sizeof(T), &data[src]);
		src += count;
		i = j;
	}
	data.Clear();
	uploads.Clear();
}

void FRenderBatch::UploadStatic()
{
	if (mStaticVertexUploads.Size() > 0)
	{
		glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
		UploadRuns(GL_ARRAY_BUFFER, mStaticNewVertices, mStaticVertexUploads);
	}
	if (mStaticIndexUploads.Size() > 0)
	{
		for (unsigned int i = 0, src = 0; i < mStaticIndexUploads.Size(); i++)
		{
			const FBatchStaticUpload &up = mStaticIndexUploads[i];
			if (mStaticIndexCopy.Size() < up.dest + up.count) mStaticIndexCopy.Resize(up.dest + up.count);
			memcpy(&mStaticIndexCopy[up.dest], &mStaticNewIndices[src], up.count * sizeof(unsigned int));
			src += up.count;
		}
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		UploadRuns(GL_ELEMENT_ARRAY_BUFFER, mStaticNewIndices, mStaticIndexUploads);
	}
}

void FRenderBatch::DrawStatic()
{
	BindArrays();
	UploadStatic();
	// The lights these primitives use must be in the GL buffer.
	if (GLRenderer->mLightBuffer != NULL) GLRenderer->mLightBuffer->Upload();

	glBindBuffer(GL_ARRAY_BUFFER, mStaticVertexBuffer);
	SetArrayPointers();
	if (glMultiDrawElements != NULL && mStaticCounts.Size() <= STATIC_MAX_RANGES)
	{
		// Nothing has to be sent.
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mStaticIndexBuffer);
		glMultiDrawElements(GL_TRIANGLES, &mStaticCounts[0], GL_UNSIGNED_INT, &mStaticOffsets[0], mStaticCounts.Size());
	}
	else
	{
		// Some drivers draw each range separately. When there are many, it's faster
		// to send their indices and draw them all at once.
		mStaticGathered.Clear();
		for (unsigned int i = 0; i < mStaticCounts.Size(); i++)
		{
			const unsigned int first = (unsigned int)(((const char *)mStaticOffsets[i] - (const char *)NULL) / sizeof(unsigned int));
			const unsigned int at = mStaticGathered.Reserve(mStaticCounts[i]);
			memcpy(&mStaticGathered[at], &mStaticIndexCopy[first], mStaticCounts[i] * sizeof(unsigned int));
		}
		const unsigned int size = mStaticGathered.Size() * sizeof(unsigned int);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
		if (mIndexPos + size > INDEX_BUFFER_SIZE)
		{
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
			mIndexPos = 0;
		}
		Upload(GL_ELEMENT_ARRAY_BUFFER, mIndexPos, size, &mStaticGathered[0]);
		glDrawElements(GL_TRIANGLES, mStaticGathered.Size(), GL_UNSIGNED_INT, (const char *)NULL + mIndexPos);
		mIndexPos += size;
	}
	batch_drawcalls++;
	mStaticCounts.Clear();
	mStaticOffsets.Clear();

	glBindBuffer(GL_ARRAY_BUFFER, mVertexBuffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mIndexBuffer);
	SetArrayPointers();
}

//==========================================================================
//
// Vertex attributes
//
//==========================================================================

void FRenderBatch::Color(float r, float g, float b, float a)
{
	mAttrKeyValid = false;
	mCurrent.color[0] = r;
	mCurrent.color[1] = g;
	mCurrent.color[2] = b;
	mCurrent.color[3] = a;
	if (!mActive) glColor4f(r, g, b, a);
}

void FRenderBatch::LightLevel(float light)
{
	mAttrKeyValid = false;
	mCurrent.lightlevel = light;
	if (!mActive) glVertexAttrib1f(VATTR_LIGHTLEVEL, light);
}

void FRenderBatch::FogParams(float factor, float dist, float density)
{
	mAttrKeyValid = false;
	mCurrent.fogparams[0] = factor;
	mCurrent.fogparams[1] = dist;
	mCurrent.fogparams[2] = density;
}

void FRenderBatch::LightIndex(float index)
{
	if (index != mCurrent.lightindex)
	{
		mAttrKeyValid = false;
		mCurrent.lightindex = index;
	}
	if (!mActive) glVertexAttrib1f(VATTR_LIGHTINDEX, index);
}

void FRenderBatch::GlowDistance(float top, float bottom)
{
	mAttrKeyValid = false;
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
	if (mVertexCount == 0) PrepareVertexSpace();
	mPrimType = type;
	mPrimStart = mVertexCount;
	mCacheSlot = NULL;
}

bool FRenderBatch::BeginCachedPrimitive(int type, const FBatchKey &inkey, FBatchCacheSlot &slot)
{
	if (!mActive)
	{
		glBegin(type);
		return false;
	}

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, type);

	mPrimType = type;
	if (slot.generation == mGeneration && slot.a == key.a && slot.b == key.b)
	{
		// Still in the buffer, so only the indices are needed.
		AddIndices(slot.first, slot.count);
		batch_cached++;
		if (mIndexCount >= MAX_BATCH_INDICES) DoFlush();
		return true;
	}

	if (mVertexCount == 0) PrepareVertexSpace();
	mPrimStart = mVertexCount;
	mCacheSlot = &slot;
	mCacheKey = key;
	return false;
}

//==========================================================================
//
// Adds the current vertex attributes and the primitive type to the key.
// All subsectors of a flat use the same key so remember the last result.
//
//==========================================================================

const FBatchKey &FRenderBatch::FinishKey(const FBatchKey &inkey, int type)
{
	if (!mAttrKeyValid)
	{
		mAttrKey = FBatchKey();
		for (int i = 0; i < 4; i++) mAttrKey.Add(mCurrent.color[i]);
		for (int i = 0; i < 3; i++) mAttrKey.Add(mCurrent.fogparams[i]);
		mAttrKey.Add(mCurrent.lightlevel);
		mAttrKey.Add(mCurrent.glowdist[0]);
		mAttrKey.Add(mCurrent.glowdist[1]);
		mAttrKey.Add(mCurrent.lightindex);
		mAttrKeyValid = true;
		mLastKeyValid = false;
	}
	if (!mLastKeyValid || !(mLastInKey == inkey) || mLastType != type)
	{
		mLastOutKey = inkey;
		mLastOutKey.Add(mAttrKey.a);
		mLastOutKey.Add(mAttrKey.b);
		mLastOutKey.Add((unsigned int)type);
		mLastOutKey.Finish();
		mLastInKey = inkey;
		mLastType = type;
		mLastKeyValid = true;
	}
	return mLastOutKey;
}

//==========================================================================
//
// Cached groups of primitives. A group's indices are stored as they are,
// because they already point to the absolute vertex positions.
//
//==========================================================================


bool FRenderBatch::BeginCachedGroup(const FBatchKey &inkey, FBatchCacheSlot &slot)
{
	mGroupSlot = NULL;
	if (!mActive) return false;

	if (!(mBlend == mAppliedBlend))
	{
		Flush();
		ApplyBlendState();
	}

	const FBatchKey &key = FinishKey(inkey, GROUP_TYPE);
	if (slot.generation == mGeneration && slot.a == key.a && slot.b == key.b)
	{
		const unsigned int count = slot.count;
		if (mIndexCount + count > mIndices.Size()) mIndices.Reserve(MAX(4096u, mIndices.Size() + count));
		memcpy(&mIndices[mIndexCount], &mGroupIndices[slot.first], count * sizeof(unsigned int));
		mIndexCount += count;
		batch_primitives++;
		batch_cached++;
		if (mIndexCount >= MAX_BATCH_INDICES) DoFlush();
		return true;
	}

	// Record the group. It can only be stored if it ends up in one batch.
	mGroupSlot = &slot;
	mGroupKey = key;
	mGroupStartIndex = mIndexCount;
	mGroupGeneration = mGeneration;
	mGroupFlushCount = mFlushCount;
	return false;
}

void FRenderBatch::EndCachedGroup()
{
	FBatchCacheSlot *slot = mGroupSlot;
	mGroupSlot = NULL;
	if (slot == NULL) return;

	if (mGeneration == mGroupGeneration && mFlushCount == mGroupFlushCount && mIndexCount > mGroupStartIndex)
	{
		const unsigned int count = mIndexCount - mGroupStartIndex;
		const unsigned int first = mGroupIndices.Reserve(count);
		memcpy(&mGroupIndices[first], &mIndices[mGroupStartIndex], count * sizeof(unsigned int));
		slot->a = mGroupKey.a;
		slot->b = mGroupKey.b;
		slot->first = first;
		slot->count = count;
		slot->generation = mGeneration;
	}
}

void FRenderBatch::EndPrimitive()
{
	if (!mActive)
	{
		glEnd();
		return;
	}

	const unsigned int count = mVertexCount - mPrimStart;
	FBatchCacheSlot *slot = mCacheSlot;
	mCacheSlot = NULL;
	if (count < 3)
	{
		mVertexCount = mPrimStart;
		return;
	}

	AddIndices(mBatchBase + mPrimStart, count);

	if (slot != NULL)
	{
		// The vertices will be uploaded with this batch and stay where they are.
		slot->a = mCacheKey.a;
		slot->b = mCacheKey.b;
		slot->first = mBatchBase + mPrimStart;
		slot->count = count;
		slot->generation = mGeneration;
	}

	if (mVertexCount >= MAX_BATCH_VERTICES || mIndexCount >= MAX_BATCH_INDICES) DoFlush();
}

//==========================================================================
//
// Render state
//
//==========================================================================

//==========================================================================
//
// Normal translucency (source alpha, 1 - source alpha), additive translucency
// (source alpha, 1), opaque drawing (1, 0) and additive color blending
// (source color, 1) can all be done with (1, 1 - source alpha) when the shader
// does the multiplication by the source factor and sends 1 - destination
// factor as alpha. The blend mode is 0 for normal, 1 for additive, 2 for
// opaque and 3 for color blending, as in main.fp. Returns false for all other
// blend modes.
//
//==========================================================================

bool FRenderBatch::GetPremultiplyParams(float &alphathreshold, float &blendmode) const
{
	if (!mActive || mBlend.BlendEquation != GL_FUNC_ADD) return false;
	if (mBlend.SrcBlend == GL_SRC_ALPHA && mBlend.DstBlend == GL_ONE_MINUS_SRC_ALPHA) blendmode = 0.f;
	else if (mBlend.SrcBlend == GL_SRC_ALPHA && mBlend.DstBlend == GL_ONE) blendmode = 1.f;
	else if (mBlend.SrcBlend == GL_ONE && mBlend.DstBlend == GL_ZERO) blendmode = 2.f;
	else if (mBlend.SrcBlend == GL_SRC_COLOR && mBlend.DstBlend == GL_ONE) blendmode = 3.f;
	else return false;
	if (!mBlend.AlphaTest) alphathreshold = -1.f;
	else if (mBlend.AlphaFunc == GL_GEQUAL) alphathreshold = mBlend.AlphaThreshold;
	else return false;
	return true;
}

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
