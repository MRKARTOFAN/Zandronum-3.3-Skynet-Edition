#ifndef __GL_BATCH_H
#define __GL_BATCH_H

#include "tarray.h"

//==========================================================================
//
// FRenderBatch
//
// Collects the walls, flats, sprites, decals and dynamic lights of a draw
// list and sends everything that shares the same GL state to the driver with
// one single draw call, instead of issuing one for each wall segment, each
// subsector and each sprite.
//
// The order in which the primitives are drawn is never changed. A batch ends
// as soon as something is needed that isn't a vertex attribute, for example
// another texture or another blend mode. The values that differ most often
// between two primitives (color, light level, fog density) are attributes.
//
// How this is supposed to be used:
//
//  - Between Begin and End, all primitives must go through BeginPrimitive,
//    TexCoord, Vertex and EndPrimitive.
//  - Code which needs to use OpenGL directly in there has to be put between
//    Suspend and Resume (FRenderBatchSuspender does this automatically).
//  - When batching isn't active, all functions do the same as the respective
//    OpenGL functions. The calling code doesn't have to care about this.
//
//==========================================================================

struct FBatchVertex
{
	float x, z, y;			// same order as in FFlatVertex
	float u, v;
	float color[4];
	float fogparams[3];
	float lightlevel;
	float glowdist[2];
};

class FRenderBatch
{
	enum
	{
		VERTEX_BUFFER_SIZE = 4*1024*1024,
		INDEX_BUFFER_SIZE = 1024*1024,
		// A batch must always fit into the buffers.
		MAX_BATCH_VERTICES = 16384,
	};

	struct FBlendState
	{
		int SrcBlend, DstBlend, BlendEquation;
		int AlphaFunc;
		float AlphaThreshold;
		bool AlphaTest;

		bool operator== (const FBlendState &o) const
		{
			return SrcBlend == o.SrcBlend && DstBlend == o.DstBlend && BlendEquation == o.BlendEquation &&
				AlphaFunc == o.AlphaFunc && AlphaThreshold == o.AlphaThreshold && AlphaTest == o.AlphaTest;
		}
	};

	bool mActive;
	bool mArraysBound;

	unsigned int mVertexBuffer, mIndexBuffer;
	unsigned int mVertexPos, mIndexPos;		// Write positions inside the buffers

	TArray<FBatchVertex> mVertices;
	TArray<unsigned int> mIndices;
	unsigned int mVertexCount, mIndexCount;	// used entries of these arrays, they never shrink

	int mPrimType;
	unsigned int mPrimStart;

	FBatchVertex mCurrent;			// the current vertex attributes
	FBlendState mBlend;				// the requested state
	FBlendState mAppliedBlend;		// the state that the driver knows about

	void ApplyBlendState();
	void BindArrays();
	void UnbindArrays();
	void Upload(unsigned int target, unsigned int offset, unsigned int size, const void *data);
	void DoFlush();
	void GrowVertexArray();

public:
	FRenderBatch();

	void CreateBuffers();
	void DeleteBuffers();

	void Begin();
	void End();
	void Suspend() { End(); }
	void Resume();

	bool IsActive() const
	{
		return mActive;
	}

	// Must be called before changing any GL state that's not handled by this class.
	void Flush()
	{
		if (mIndexCount > 0) DoFlush();
	}

	// Vertex attributes
	void Color(float r, float g, float b, float a = 1.f);
	void LightLevel(float light);
	void FogParams(float factor, float dist, float density);	// only does something while batching
	void GlowDistance(float top, float bottom);

	// Primitives. type can be GL_TRIANGLE_FAN or GL_TRIANGLE_STRIP.
	void BeginPrimitive(int type);

	void TexCoord(float u, float v)
	{
		mCurrent.u = u;
		mCurrent.v = v;
		if (!mActive) glTexCoord2f(u, v);
	}

	void Vertex(float x, float z, float y)
	{
		if (!mActive)
		{
			glVertex3f(x, z, y);
			return;
		}
		if (mVertexCount == mVertices.Size()) GrowVertexArray();
		mCurrent.x = x;
		mCurrent.z = z;
		mCurrent.y = y;
		mVertices[mVertexCount++] = mCurrent;
	}

	void EndPrimitive();

	// Render state. These are only called by FRenderState and return false if the caller has to set the state itself.
	bool BlendFunc(int src, int dst);
	bool BlendEquation(int eq);
	bool AlphaFunc(int func, float threshold);
	bool EnableAlphaTest(bool on);
};

extern FRenderBatch gl_Batch;

class FRenderBatchSuspender
{
	bool mSuspended;

public:
	FRenderBatchSuspender(bool condition = true)
	{
		mSuspended = condition && gl_Batch.IsActive();
		if (mSuspended) gl_Batch.Suspend();
	}

	~FRenderBatchSuspender()
	{
		if (mSuspended) gl_Batch.Resume();
	}
};

#endif
