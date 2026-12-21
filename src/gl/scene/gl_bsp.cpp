/*
** gl_bsp.cpp
** Main rendering loop / BSP traversal / visibility clipping
**
**---------------------------------------------------------------------------
** Copyright 2000-2005 Christoph Oelckers
** All rights reserved.
**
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

#include "p_lnspec.h"
#include "p_local.h"
#include "a_sharedglobal.h"
#include "r_sky.h"
#include "p_effect.h"
#include "po_man.h"

#include "gl/renderer/gl_renderer.h"
#include "gl/data/gl_data.h"
#include "gl/data/gl_vertexbuffer.h"
#include "gl/scene/gl_clipper.h"
#include "gl/scene/gl_portal.h"
#include "gl/scene/gl_wall.h"
#include "gl/utility/gl_clock.h"

#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <exception>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <emmintrin.h>
#define SETUP_X86
#endif
#ifdef HAVE_FPU_CONTROL
#include <fpu_control.h>
#endif
#include <float.h>

EXTERN_CVAR(Bool, gl_render_segs)

Clipper clipper;


// [BB] Don't allow this in release builds.
CVAR(Bool, gl_render_things, true, CVAR_DEBUGONLY)
CVAR(Bool, gl_render_walls, true, CVAR_DEBUGONLY)
CVAR(Bool, gl_render_flats, true, CVAR_DEBUGONLY)


//==========================================================================
//
// The walk's own bookkeeping. These used to be marks in the map structures
// (vertex_t::viewangle, line_t::validcount, the SSRF_PROCESSED bit of
// sectorrenderflags), but the setup thread reads those structures while
// the walk runs, and every write to them takes the cache line away from
// the other core. The values are the same as before.
//
//==========================================================================

struct FWalkClipAngle
{
	angle_t angle;
	int time;
};
static TArray<FWalkClipAngle> WalkClipAngles;	// per vertex, like vertex_t::GetClipAngle
static TArray<int> WalkLineValid;				// per line, like line_t::validcount
static TArray<unsigned> WalkSectorDone;			// per sector: walk number when its flats were processed
static unsigned walknumber;
static GLPortal *walkportal;					// GLRenderer->mCurrentPortal
static FFlatVertexBuffer *walkvbo;				// GLRenderer->mVBO

static void StartWalk()
{
	if (WalkClipAngles.Size() != (unsigned)numvertexes)
	{
		WalkClipAngles.Resize(numvertexes);
		if (numvertexes > 0) memset(&WalkClipAngles[0], 0, numvertexes * sizeof(FWalkClipAngle));
	}
	if (WalkLineValid.Size() != (unsigned)numlines)
	{
		WalkLineValid.Resize(numlines);
		if (numlines > 0) memset(&WalkLineValid[0], 0, numlines * sizeof(int));
	}
	if (WalkSectorDone.Size() != (unsigned)numsectors)
	{
		WalkSectorDone.Resize(numsectors);
		if (numsectors > 0) memset(&WalkSectorDone[0], 0, numsectors * sizeof(unsigned));
		walknumber = 0;
	}
	if (++walknumber == 0)
	{
		memset(&WalkSectorDone[0], 0, numsectors * sizeof(unsigned));
		walknumber = 1;
	}
	walkportal = GLRenderer->mCurrentPortal;
	walkvbo = GLRenderer->mVBO;
}

static inline angle_t WalkClipAngle(vertex_t *v)
{
	if (v >= vertexes && v < vertexes + numvertexes)
	{
		FWalkClipAngle &c = WalkClipAngles[unsigned(v - vertexes)];
		if (c.time != Clipper::anglecache)
		{
			c.time = Clipper::anglecache;
			c.angle = R_PointToPseudoAngle(viewx, viewy, v->x, v->y);
		}
		return c.angle;
	}
	return v->GetClipAngle();	// polyobject vertices
}

static inline int &LineValid(line_t *line)
{
	return WalkLineValid[unsigned(line - lines)];
}

static void UnclipSubsector(subsector_t *sub)
{
	int count = sub->numlines;
	seg_t * seg = sub->firstline;

	while (count--)
	{
		angle_t startAngle = WalkClipAngle(seg->v2);
		angle_t endAngle = WalkClipAngle(seg->v1);

		// Back side, i.e. backface culling	- read: endAngle >= startAngle!
		if (startAngle-endAngle >= ANGLE_180)  
		{
			clipper.SafeRemoveClipRange(startAngle, endAngle);
		}
		seg++;
	}
}

//==========================================================================
//
// R_AddLine
// Clips the given segment
// and adds any visible pieces to the line list.
//
//==========================================================================

// making these 2 variables global instead of passing them as function parameters is faster.
static subsector_t *currentsubsector;
static sector_t *currentsector;
static sector_t *currentrealsector;	// the sector currentsector was made from
static area_t currentarea;			// the area currentsector was made with

//==========================================================================
//
// Setup thread
//
// The BSP walk and the clipper must run in order on one thread, but the
// walls, flats and sprites it finds only need their own data. With
// gl_setupthread they are handed to a second thread as jobs and made
// there while this thread keeps walking. The jobs are run strictly in
// the order they were made, by one thread at a time, so the draw lists
// come out exactly as they do without the thread.
//
// Things the jobs must not depend on, because the walk changes them:
// - in_area: it's per thread and each job carries the value it had.
// - the fake sectors: they live on the walker's stack, so each job says
//   how to make them again (sector + area).
// - portal lists: sector stack portals are added by jobs too, so all
//   portals are made in the original order.
//
//==========================================================================

CVAR(Bool, gl_setupthread, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

struct FSetupJob
{
	enum
	{
		Wall,
		Flats,
		Sprites,
		Particles,
		StackPortal
	};
	enum
	{
		BackNone,		// no back sector
		BackFront,		// the back sector is the front sector
		BackDirect,		// use 'back' as it is
		BackFake		// make it with gl_FakeFlat(back, area, true)
	};

	BYTE type;
	BYTE frontfake;		// front must be made with gl_FakeFlat(front, frontarea, false)
	BYTE frontarea;
	BYTE backtype;
	BYTE backarea;
	BYTE viewarea;		// in_area when the job was made
	subsector_t *sub;
	sector_t *front;
	sector_t *back;
	void *data;			// seg_t or FPortal
};

static inline void SetupPause()
{
#ifdef SETUP_X86
	_mm_pause();
#else
	std::this_thread::yield();
#endif
}

class FSetupThread
{
	enum
	{
		CHUNKBITS = 12,
		CHUNKSIZE = 1 << CHUNKBITS,
		MAXCHUNKS = 4096,			// 16 million jobs per scene
		SPINMICROSECONDS = 300,		// how long the thread waits for the next scene before it sleeps
		PUBLISHGROUP = 16			// jobs per store to mPublished
	};
	enum
	{
		OwnerNone,		// scene open, nobody runs its jobs yet
		OwnerWorker,
		OwnerMain,
		OwnerClosed		// no scene
	};

	// The thread's buffers for fake sectors.
	struct FContext
	{
		sector_t frontbuf;
		sector_t backbuf;
	};

	// The walker writes mCount for every job and the setup thread keeps
	// reading mPublished, so they must not share a cache line with each
	// other or with anything else.
	char mPad0[64];
	unsigned mCount;			// jobs made in this scene (walker only)
	unsigned mUnpublished;		// jobs made but not published yet (walker only)
	char mPad1[64];
	std::atomic<unsigned> mPublished;
	char mPad2[64];
	std::atomic<bool> mFinished;
	std::atomic<bool> mWorkerDone;
	std::atomic<int> mOwner;
	std::atomic<unsigned> mScene;
	char mPad3[64];
	std::exception_ptr mError;	// thrown by a job on the worker
	FSetupJob *mChunks[MAXCHUNKS];

	std::mutex mMutex;
	std::condition_variable mWake;
	bool mSleeping;
	bool mPrewake;

	std::thread *mThread;
	FContext mWorkerContext;
	FContext mMainContext;

	unsigned mMXCSR;

	FSetupJob &Job(unsigned i)
	{
		return mChunks[i >> CHUNKBITS][i & (CHUNKSIZE - 1)];
	}

	void Run(const FSetupJob &job, FContext &ctx)
	{
		in_area = (area_t)job.viewarea;

		sector_t *front = job.front;
		if (job.frontfake) front = gl_FakeFlat(job.front, &ctx.frontbuf, (area_t)job.frontarea, false);

		switch (job.type)
		{
		case FSetupJob::Wall:
		{
			sector_t *back;
			switch (job.backtype)
			{
			default:
			case FSetupJob::BackNone:	back = NULL; break;
			case FSetupJob::BackFront:	back = front; break;
			case FSetupJob::BackDirect:	back = job.back; break;
			case FSetupJob::BackFake:	back = gl_FakeFlat(job.back, &ctx.backbuf, (area_t)job.backarea, true); break;
			}
			GLWall wall;
			wall.sub = job.sub;
			wall.Process((seg_t *)job.data, front, back);
			break;
		}

		case FSetupJob::Flats:
			GLRenderer->ProcessSector(front);
			break;

		case FSetupJob::Sprites:
			for (AActor * thing = job.sub->sector->thinglist; thing; thing = thing->snext)
			{
				GLRenderer->ProcessSprite(thing, front);
			}
			break;

		case FSetupJob::Particles:
			for (WORD i = ParticlesInSubsec[DWORD(job.sub-subsectors)]; i != NO_PARTICLE; i = Particles[i].snext)
			{
				GLRenderer->ProcessParticle(&Particles[i], front);
			}
			break;

		case FSetupJob::StackPortal:
			((FPortal *)job.data)->GetGLPortal()->AddSubsector(job.sub);
			break;
		}
	}

	// Runs the jobs of the current scene until the walker has finished it.
	void RunScene(FContext &ctx)
	{
		unsigned done = 0;
		for (;;)
		{
			unsigned count = mPublished.load(std::memory_order_acquire);
			if (done < count)
			{
				do Run(Job(done++), ctx); while (done < count);
			}
			else if (mFinished.load(std::memory_order_acquire))
			{
				// everything was published before mFinished was set
				if (done == mPublished.load(std::memory_order_acquire)) return;
			}
			else SetupPause();
		}
	}

	void WorkerLoop()
	{
#ifdef SETUP_X86
		_mm_setcsr(mMXCSR);
#endif
		// same x87 precision as the main thread (see D_DoomMain)
#if defined(_FPU_GETCW) && defined(_FPU_EXTENDED) && defined(_FPU_DOUBLE)
		{
			int cw;
			_FPU_GETCW(cw);
			cw = (cw & ~_FPU_EXTENDED) | _FPU_DOUBLE;
			_FPU_SETCW(cw);
		}
#elif defined(_PC_53) && !defined(_WIN64)
		_control87(_PC_53, _MCW_PC);
#endif

		unsigned lastscene = 0;
		for (;;)
		{
			// Wait for a new scene: spin for a short time, then sleep.
			if (mScene.load(std::memory_order_acquire) == lastscene)
			{
				auto start = std::chrono::steady_clock::now();
				int spins = 0;
				while (mScene.load(std::memory_order_acquire) == lastscene)
				{
					SetupPause();
					if (++spins == 256)
					{
						spins = 0;
						if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(SPINMICROSECONDS))
						{
							std::unique_lock<std::mutex> lock(mMutex);
							mSleeping = true;
							while (mScene.load(std::memory_order_acquire) == lastscene && !mPrewake) mWake.wait(lock);
							mSleeping = false;
							mPrewake = false;
							start = std::chrono::steady_clock::now();
						}
					}
				}
			}
			lastscene = mScene.load(std::memory_order_acquire);

			int expected = OwnerNone;
			if (!mOwner.compare_exchange_strong(expected, OwnerWorker, std::memory_order_acq_rel)) continue;	// the walker ran it itself
			lastscene = mScene.load(std::memory_order_acquire);

			try
			{
				RunScene(mWorkerContext);
			}
			catch (...)
			{
				// Hand the error to the walker. It throws it after the scene.
				mError = std::current_exception();
			}
			mWorkerDone.store(true, std::memory_order_release);
		}
	}

	FSetupThread()
	{
		memset(mChunks, 0, sizeof(mChunks));
		mCount = 0;
		mUnpublished = 0;
		mPublished.store(0);
		mFinished.store(true);
		mWorkerDone.store(true);
		mOwner.store(OwnerClosed);
		mScene.store(0);
		mSleeping = false;
		mPrewake = false;
#ifdef SETUP_X86
		mMXCSR = _mm_getcsr();
#else
		mMXCSR = 0;
#endif
		mThread = new std::thread(&FSetupThread::WorkerLoop, this);
		// The thread lives until the program ends. It's never joined, so
		// neither this object nor the thread object may ever be destroyed.
		mThread->detach();
	}

public:
	static bool Usable();

	FSetupJob &NewJob(int type, subsector_t *sub, sector_t *realsector, sector_t *fakesector, area_t area, void *data)
	{
		unsigned i = mCount;
		FSetupJob *&chunk = mChunks[i >> CHUNKBITS];
		if (chunk == NULL) chunk = new FSetupJob[CHUNKSIZE];
		FSetupJob &job = chunk[i & (CHUNKSIZE - 1)];
		job.type = (BYTE)type;
		job.sub = sub;
		job.front = realsector;
		job.frontfake = fakesector != realsector;
		job.frontarea = (BYTE)area;
		job.backtype = FSetupJob::BackNone;
		job.backarea = 0;
		job.back = NULL;
		job.viewarea = (BYTE)in_area;
		job.data = data;
		return job;
	}

	// Makes the jobs of NewJob visible to the setup thread. This is done in
	// small groups, because every store to mPublished takes the cache line
	// away from the setup thread.
	void Publish()
	{
		++mCount;
		if (++mUnpublished == PUBLISHGROUP)
		{
			mUnpublished = 0;
			mPublished.store(mCount, std::memory_order_release);
		}
	}

	// The walk calls this when a scene looks like it's going to be big
	// enough for the thread, so the thread is awake when the jobs come.
	void PreWake()
	{
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSleeping)
		{
			mPrewake = true;
			mWake.notify_one();
		}
	}

	void BeginScene()
	{
		mCount = 0;
		mUnpublished = 0;
		mPublished.store(0, std::memory_order_relaxed);
		mFinished.store(false, std::memory_order_relaxed);
		mWorkerDone.store(false, std::memory_order_relaxed);
		mError = nullptr;
		mOwner.store(OwnerNone, std::memory_order_release);
		mScene.fetch_add(1, std::memory_order_acq_rel);
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSleeping) mWake.notify_one();
	}

	// Waits until all jobs of the scene are done. If the setup thread hasn't
	// started on them yet, they are run here.
	void EndScene(bool aborting)
	{
		mPublished.store(mCount, std::memory_order_release);
		mFinished.store(true, std::memory_order_release);
		int expected = OwnerNone;
		if (mOwner.compare_exchange_strong(expected, OwnerMain, std::memory_order_acq_rel))
		{
			if (!aborting)
			{
				area_t savedarea = in_area;
				try
				{
					RunScene(mMainContext);
				}
				catch (...)
				{
					in_area = savedarea;
					mOwner.store(OwnerClosed, std::memory_order_release);
					throw;
				}
				in_area = savedarea;
			}
		}
		else
		{
			int spins = 0;
			while (!mWorkerDone.load(std::memory_order_acquire))
			{
				SetupPause();
				if (++spins > 4096) std::this_thread::yield();
			}
		}
		mOwner.store(OwnerClosed, std::memory_order_release);
		if (mError && !aborting)
		{
			std::exception_ptr error = mError;
			mError = nullptr;
			std::rethrow_exception(error);
		}
	}
};

static FSetupThread *SetupThread;
static bool setupthreaded;	// the jobs of the current scene go to the setup thread
static bool setupcandidate;	// the current scene can switch to the setup thread
static int inlinewalls;		// walls made by the walk itself in the current scene

// Small scenes (most portal scenes, small rooms) are faster without the
// thread, so every scene starts without it. When a scene has had this many
// walls, the rest of its jobs go to the thread. The order of the jobs stays
// the same.
enum
{
	SETUP_WAKEWALLS = 64,
	SETUP_STARTWALLS = 192
};

static inline void CheckSetupThread()
{
	if (setupcandidate && !setupthreaded)
	{
		++inlinewalls;
		if (inlinewalls == SETUP_WAKEWALLS) SetupThread->PreWake();
		else if (inlinewalls == SETUP_STARTWALLS)
		{
			SetupThread->BeginScene();
			setupthreaded = true;
		}
	}
}

bool FSetupThread::Usable()
{
	if (!gl_setupthread) return false;
	if (SetupThread == NULL)
	{
		static bool tried = false;
		if (tried) return false;
		tried = true;
		if (std::thread::hardware_concurrency() < 2) return false;	// it would only slow down a single core
		try
		{
			SetupThread = new FSetupThread;
		}
		catch (...)
		{
			SetupThread = NULL;
			return false;
		}
	}
	return true;
}


static void AddLine (seg_t *seg)
{
#ifdef _DEBUG
	if (seg->linedef - lines == 38)
	{
		int a = 0;
	}
#endif

	angle_t startAngle, endAngle;
	sector_t * backsector = NULL;
	sector_t bs;

	if (walkportal)
	{
		int clipres = walkportal->ClipSeg(seg);
		if (clipres == GLPortal::PClip_InFront) return;
	}

	startAngle = WalkClipAngle(seg->v2);
	endAngle = WalkClipAngle(seg->v1);

	// Back side, i.e. backface culling	- read: endAngle >= startAngle!
	if (startAngle-endAngle<ANGLE_180)  
	{
		return;
	}

	if (seg->sidedef == NULL)
	{
		if (!(currentsubsector->flags & SSECF_DRAWN))
		{
			if (clipper.SafeCheckRange(startAngle, endAngle)) 
			{
				currentsubsector->flags |= SSECF_DRAWN;
			}
		}
		return;
	}

	if (!clipper.SafeCheckRange(startAngle, endAngle)) 
	{
		return;
	}
	if (!(currentsubsector->flags & SSECF_DRAWN)) currentsubsector->flags |= SSECF_DRAWN;

	if (!seg->backsector)
	{
		clipper.SafeAddClipRange(startAngle, endAngle);
	}
	else if (!(seg->sidedef->Flags & WALLF_POLYOBJ))	// Two-sided polyobjects never obstruct the view
	{
		if (currentsector->sectornum == seg->backsector->sectornum)
		{
			FTexture * tex = TexMan(seg->sidedef->GetTexture(side_t::mid));
			if (!tex || tex->UseType==FTexture::TEX_Null) 
			{
				// nothing to do here!
				LineValid(seg->linedef)=validcount;
				return;
			}
			backsector=currentsector;
		}
		else
		{
			// clipping checks are only needed when the backsector is not the same as the front sector
			gl_CheckViewArea(seg->v1, seg->v2, seg->frontsector, seg->backsector);

			backsector = gl_FakeFlat(seg->backsector, &bs, true);

			if (gl_CheckClip(seg->sidedef, currentsector, backsector))
			{
				clipper.SafeAddClipRange(startAngle, endAngle);
			}
		}
	}
	else 
	{
		// Backsector for polyobj segs is always the containing sector itself
		backsector = currentsector;
	}

	if (!(seg->linedef->flags & ML_MAPPED)) seg->linedef->flags |= ML_MAPPED;

	if ((seg->sidedef->Flags & WALLF_POLYOBJ) || LineValid(seg->linedef)!=validcount) 
	{
		if (!(seg->sidedef->Flags & WALLF_POLYOBJ)) LineValid(seg->linedef)=validcount;

		// [AK] Don't let clients not render walls in online games. There's very little
		// reason to do this in an online setting, and at worst, it can be used as a cheat.
		if (gl_render_walls || NETWORK_GetState() == NETSTATE_CLIENT)
		{
			SetupWall.Clock();

			CheckSetupThread();
			if (setupthreaded)
			{
				FSetupJob &job = SetupThread->NewJob(FSetupJob::Wall, currentsubsector, currentrealsector, currentsector, currentarea, seg);
				if (backsector == NULL) job.backtype = FSetupJob::BackNone;
				else if (backsector == currentsector) job.backtype = FSetupJob::BackFront;
				else
				{
					// backsector was made from seg->backsector with the current area
					job.back = seg->backsector;
					job.backtype = backsector == seg->backsector ? FSetupJob::BackDirect : FSetupJob::BackFake;
					job.backarea = (BYTE)in_area;
				}
				SetupThread->Publish();
			}
			else
			{
				GLWall wall;
				wall.sub = currentsubsector;
				wall.Process(seg, currentsector, backsector);
			}
			/*
			else
			{
				FJob *job = new FGLJobProcessWall(currentsubsector, seg, 
					currentsector->sectornum, backsector != NULL? backsector->sectornum : -1);
				GLRenderer->mThreadManager->AddJob(job);
			}
			*/
			rendered_lines++;

			SetupWall.Unclock();
		}
	}
}

//==========================================================================
//
// R_Subsector
// Determine floor/ceiling planes.
// Add sprites of things in sector.
// Draw one or more line segments.
//
//==========================================================================

static void PolySubsector(subsector_t * sub)
{
	int count = sub->numlines;
	seg_t * line = sub->firstline;

	while (count--)
	{
		if (line->linedef)
		{
			AddLine (line);
		}
		line++;
	}
}

//==========================================================================
//
// RenderBSPNode
// Renders all subsectors below a given node,
//  traversing subtree recursively.
// Just call with BSP root.
//
//==========================================================================

static void RenderPolyBSPNode (void *node)
{
	while (!((size_t)node & 1))  // Keep going until found a subsector
	{
		node_t *bsp = (node_t *)node;

		// Decide which side the view point is on.
		int side = R_PointOnSide(viewx, viewy, bsp);

		// Recursively divide front space (toward the viewer).
		RenderPolyBSPNode (bsp->children[side]);

		// Possibly divide back space (away from the viewer).
		side ^= 1;

		// It is not necessary to use the slower precise version here
		if (!clipper.CheckBox(bsp->bbox[side]))
		{
			return;
		}

		node = bsp->children[side];
	}
	PolySubsector ((subsector_t *)((BYTE *)node - 1));
}

//==========================================================================
//
// Unlilke the software renderer this function will only draw the walls,
// not the flats. Those are handled as a whole by the parent subsector.
//
//==========================================================================

static void AddPolyobjs(subsector_t *sub)
{
	if (sub->BSP == NULL || sub->BSP->bDirty)
	{
		sub->BuildPolyBSP();
	}
	if (sub->BSP->Nodes.Size() == 0)
	{
		PolySubsector(&sub->BSP->Subsectors[0]);
	}
	else
	{
		RenderPolyBSPNode(&sub->BSP->Nodes.Last());
	}
}


//==========================================================================
//
//
//
//==========================================================================

static inline void AddLines(subsector_t * sub, sector_t * sector, sector_t * realsector, area_t area)
{
	currentsector = sector;
	currentsubsector = sub;
	currentrealsector = realsector;
	currentarea = area;

	ClipWall.Clock();
	if (sub->polys != NULL)
	{
		AddPolyobjs(sub);
	}
	else
	{
		int count = sub->numlines;
		seg_t * seg = sub->firstline;

		while (count--)
		{
			if (seg->linedef == NULL)
			{
				if (!(sub->flags & SSECF_DRAWN)) AddLine (seg);
			}
			else if (!(seg->sidedef->Flags & WALLF_POLYOBJ)) 
			{
				AddLine (seg);
			}
			seg++;
		}
	}
	ClipWall.Unclock();
}


//==========================================================================
//
// R_RenderThings
//
//==========================================================================

static inline void RenderThings(subsector_t * sub, sector_t * sector, area_t fakearea)
{

	SetupSprite.Clock();
	sector_t * sec=sub->sector;
	if (sec->thinglist != NULL)
	{
		if (setupthreaded)
		{
			SetupThread->NewJob(FSetupJob::Sprites, sub, sec, sector, fakearea, NULL);
			SetupThread->Publish();
		}
		else
		{
			// Handle all things in sector.
			for (AActor * thing = sec->thinglist; thing; thing = thing->snext)
			{
				GLRenderer->ProcessSprite(thing, sector);
			}
		}
		/*
		else if (sec->thinglist != NULL)
		{
			FJob *job = new FGLJobProcessSprites(sector);
			GLRenderer->mThreadManager->AddJob(job);
		}
		*/
	}
	SetupSprite.Unclock();
}


//==========================================================================
//
// R_Subsector
// Determine floor/ceiling planes.
// Add sprites of things in sector.
// Draw one or more line segments.
//
//==========================================================================

static void DoSubsector(subsector_t * sub)
{
	unsigned int i;
	sector_t * sector;
	sector_t * fakesector;
	sector_t fake;
	
	// check for visibility of this entire subsector. This requires GL nodes.
	// (disabled because it costs more time than it saves.)
	//if (!clipper.CheckBox(sub->bbox)) return;


#ifdef _DEBUG
	if (sub->sector-sectors==931)
	{
		int a = 0;
	}
#endif

	sector=sub->sector;
	if (!sector) return;

	// If the mapsections differ this subsector can't possibly be visible from the current view point
	if (!(currentmapsection[sub->mapsection>>3] & (1 << (sub->mapsection & 7)))) return;

	if (gl_drawinfo->ss_renderflags[sub-subsectors] & SSRF_SEEN)
	{
		// This means that we have reached a subsector in a portal that has been marked 'seen'
		// from the other side of the portal. This means we must clear the clipper for the
		// range this subsector spans before going on.
		UnclipSubsector(sub);
	}

	area_t fakearea = in_area;
	fakesector=gl_FakeFlat(sector, &fake, false);

	if (sector->validcount != validcount)
	{
		walkvbo->CheckUpdate(sector);
	}

	// [RH] Add particles
	//int shade = LIGHT2SHADE((floorlightlevel + ceilinglightlevel)/2 + r_actualextralight);
	// [AK] Don't let clients not render things in online games.
	if (gl_render_things || NETWORK_GetState() == NETSTATE_CLIENT)
	{
		SetupSprite.Clock();

		if (setupthreaded)
		{
			if (ParticlesInSubsec[DWORD(sub-subsectors)] != NO_PARTICLE)
			{
				SetupThread->NewJob(FSetupJob::Particles, sub, sector, fakesector, fakearea, NULL);
				SetupThread->Publish();
			}
		}
		else
		{
			for (i = ParticlesInSubsec[DWORD(sub-subsectors)]; i != NO_PARTICLE; i = Particles[i].snext)
			{
				GLRenderer->ProcessParticle(&Particles[i], fakesector);
			}
		}
		/*
		else if (ParticlesInSubsec[DWORD(sub-subsectors)] != NO_PARTICLE)
		{
			FJob job = new FGLJobProcessParticles(sub);
			GLRenderer->mThreadManager->AddJob(job);
		}
		*/
		SetupSprite.Unclock();
	}

	AddLines(sub, fakesector, sector, fakearea);

	// BSP is traversed by subsector.
	// A sector might have been split into several
	//	subsectors during BSP building.
	// Thus we check whether it was already added.
	if (sector->validcount != validcount)
	{
		// Well, now it will be done.
		sector->validcount = validcount;

		// [AK] Don't let clients not render things in online games.
		if (gl_render_things || NETWORK_GetState() == NETSTATE_CLIENT)
		{
			RenderThings(sub, fakesector, fakearea);
		}
		if (!(sector->MoreFlags & SECF_DRAWN)) sector->MoreFlags |= SECF_DRAWN;
	}

	// [AK] Don't let clients not render flats in online games. There's very little
	// reason to do this in an online setting, and at worst, it can be used as a cheat.
	if (gl_render_flats || NETWORK_GetState() == NETSTATE_CLIENT)
	{
		// Subsectors with only 2 lines cannot have any area!
		if (sub->numlines>2 || (sub->hacked&1)) 
		{
			// Exclude the case when it tries to render a sector with a heightsec
			// but undetermined heightsec state. This can only happen if the
			// subsector is obstructed but not excluded due to a large bounding box.
			// Due to the way a BSP works such a subsector can never be visible
			if (!sector->heightsec || sector->heightsec->MoreFlags & SECF_IGNOREHEIGHTSEC || in_area!=area_default)
			{
				if (sector != sub->render_sector)
				{
					sector = sub->render_sector;
					// the planes of this subsector are faked to belong to another sector
					// This means we need the heightsec parts and light info of the render sector, not the actual one.
					fakearea = in_area;
					fakesector = gl_FakeFlat(sector, &fake, false);
				}

				unsigned &done = WalkSectorDone[sub->render_sector->sectornum];
				if (done != walknumber)
				{
					done = walknumber;

					SetupFlat.Clock();
					if (setupthreaded)
					{
						SetupThread->NewJob(FSetupJob::Flats, sub, sector, fakesector, fakearea, NULL);
						SetupThread->Publish();
					}
					else
					{
						GLRenderer->ProcessSector(fakesector);
					}
					/*
					else
					{
						FJob *job = new FGLJobProcessFlats(sub);
						GLRenderer->mThreadManager->AddJob(job);
					}
					*/
					SetupFlat.Unclock();
				}
				// mark subsector as processed - but mark for rendering only if it has an actual area.
				gl_drawinfo->ss_renderflags[sub-subsectors] = 
					(sub->numlines > 2) ? SSRF_PROCESSED|SSRF_RENDERALL : SSRF_PROCESSED;
				if (sub->hacked & 1) gl_drawinfo->AddHackedSubsector(sub);

				FPortal *portal;

				// Walls can make portals too, so the portals must be made in
				// the same order as the walls are processed.
				portal = fakesector->portals[sector_t::ceiling];
				if (portal != NULL)
				{
					if (setupthreaded)
					{
						SetupThread->NewJob(FSetupJob::StackPortal, sub, NULL, NULL, area_default, portal);
						SetupThread->Publish();
					}
					else
					{
						GLSectorStackPortal *glportal = portal->GetGLPortal();
						glportal->AddSubsector(sub);
					}
				}

				portal = fakesector->portals[sector_t::floor];
				if (portal != NULL)
				{
					if (setupthreaded)
					{
						SetupThread->NewJob(FSetupJob::StackPortal, sub, NULL, NULL, area_default, portal);
						SetupThread->Publish();
					}
					else
					{
						GLSectorStackPortal *glportal = portal->GetGLPortal();
						glportal->AddSubsector(sub);
					}
				}
			}
		}
	}
}




//==========================================================================
//
// RenderBSPNode
// Renders all subsectors below a given node,
//  traversing subtree recursively.
// Just call with BSP root.
//
//==========================================================================

static void RenderBSPNode (void *node)
{
	if (numnodes == 0)
	{
		DoSubsector (subsectors);
		return;
	}
	while (!((size_t)node & 1))  // Keep going until found a subsector
	{
		node_t *bsp = (node_t *)node;

		// Decide which side the view point is on.
		int side = R_PointOnSide(viewx, viewy, bsp);

		// Recursively divide front space (toward the viewer).
		RenderBSPNode (bsp->children[side]);

		// Possibly divide back space (away from the viewer).
		side ^= 1;

		// It is not necessary to use the slower precise version here
		if (!clipper.CheckBox(bsp->bbox[side]))
		{
			if (!(gl_drawinfo->no_renderflags[bsp-nodes] & SSRF_SEEN))
				return;
		}

		node = bsp->children[side];
	}
	DoSubsector ((subsector_t *)((BYTE *)node - 1));
}

//==========================================================================
//
// Walks the BSP of one scene. With gl_setupthread the walls, flats and
// sprites found by the walk are made by the setup thread while this
// thread goes on walking. They are made in the same order as without it.
//
//==========================================================================

void gl_RenderBSPNode (void *node)
{
	StartWalk();
	setupcandidate = FSetupThread::Usable();
	setupthreaded = false;
	inlinewalls = 0;
	try
	{
		RenderBSPNode(node);
	}
	catch(...)
	{
		if (setupthreaded) SetupThread->EndScene(true);
		setupthreaded = setupcandidate = false;
		throw;
	}
	if (setupthreaded)
	{
		SetupThread->EndScene(false);
	}
	setupthreaded = setupcandidate = false;
}
