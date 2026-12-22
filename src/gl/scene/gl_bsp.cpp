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

#include "gl/system/gl_system.h"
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
#include "gl/system/gl_interface.h"
#include "gl/renderer/gl_renderstate.h"
#include "gl/renderer/gl_batch.h"
#include "c_dispatch.h"
#include "doomstat.h"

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
// Occlusion culling with the graphics card's occlusion queries
//
// The clipper above can only skip what is completely hidden from floor to
// ceiling. In maps with tall rooms full of windows, railings and ledges
// that is almost nothing: in the busiest views of Sunder MAP15 the walk made
// 20000 to 30000 walls per frame, and only 1 or 2 of every 100 had a single
// visible pixel.
//
// So the map is split into regions: BSP subtrees with at most
// OCC_REGION_SIZE subsectors. After the main view's opaque geometry has been
// drawn, the bounding boxes of some regions are drawn invisibly, each with an
// occlusion query that counts how many of its pixels would be in front of
// what's already there. A region whose box has no visible pixel is skipped by
// the walk in the next frames: its walls, flats and actors are not made.
//
// - A hidden region is tested again in every frame where the viewer moved
//   or turned or a sector or polyobject moved, so it comes back one frame
//   after it can be seen. Only results from the last frame are used for this.
//   If the card hasn't finished them, the region is drawn.
//   The boxes are made larger than the regions so that this happens a bit
//   before anything in them can be seen.
// - Other regions are tested again every OCC_RETEST frames.
// - What's hidden doesn't depend on the direction the viewer looks, only on
//   where the viewer is, as long as the whole box was inside the view. Then
//   turning around doesn't need new tests. Moving more than OCC_MOVE units
//   from where the test was made does, and so does going through a wall
//   (with noclip) or a jump in one frame (teleports, but also falling fast
//   or a fast lift with a low frame rate). If a part of the box was outside the view, nothing is
//   known about that part, so the result is only used as long as no edge of
//   the view that cut the box has moved further out over the box since then.
//   If the near plane cut the box, only its back was tested, so the result
//   is not used at all.
// - Results are read when the card has them. The renderer waits at most
//   OCC_WAIT_US for the last frame's results.
// - Regions with polyobjects, 3D floors or sector portals are never skipped.
// - Only the main view uses it, not portals, mirrors or camera textures.
//
//==========================================================================

static bool occ_forget;		// set when the old results must not be used

CUSTOM_CVAR(Bool, gl_occlusion, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	occ_forget = true;
}

bool gl_OcclusionMainView;	// set by FGLRenderer::RenderViewpoint

namespace
{
	enum
	{
		OCC_REGION_SIZE = 32,		// subsectors
		OCC_RETEST = 4,				// frames
		OCC_POOLS = 4,				// frames whose queries can be on the way at the same time
		OCC_MIN_SUBSECTORS = 256,	// smaller maps don't need it
		OCC_WAIT_US = 500,			// longest wait for the last frame's results
	};
	const double OCC_MOVE = 64;		// units
	const double OCC_JUMP = 32;		// a move of more than this in one frame is a jump
	const double OCC_JUMP_Z = 8;	// up or down
	const double OCC_GROW = 48;		// how much larger the boxes are than the regions
	const double OCC_GROW_UP = 96;	// and above the ceiling, for sprites and sky walls
	const double OCC_MARGIN = 0.1;	// and this much per unit of distance from the viewer

	struct FOccRegion
	{
		fixed_t box[4];				// BOXTOP etc.
		float zmin, zmax;
		bool nevercull;
		bool hidden;				// result of the newest test that was read
		int resultframe;			// frame of that test
		int queryframe;				// frame of the last test that was made
		float testx, testy, testz;	// where the viewer was for the newest result
		unsigned char cut;			// edges of the view that cut the box for that result, bits 0-3
		float edges[4][4];			// those edges, as planes
		float tested[6];			// the box that was tested: x, height, y; low, then high
	};

	struct FOccQuery
	{
		int region;
		unsigned char cut;			// edges of the view that cut the box
		bool nearclip;				// a part of the box was behind the near plane
		float x, y, z;				// viewer
		float tested[6];
	};

	struct FOccPool
	{
		TArray<unsigned int> queries;	// GL query objects, as many as were needed so far
		TArray<FOccQuery> issued;
		int frame;
		float edges[4][4];			// left, right, bottom, top edges of the view as planes
	};

	struct FOccPlanes
	{
		fixed_t f[4], c[4];
	};

	struct FOcclusion
	{
		bool active;				// for this walk
		bool walked;				// a main view walk happened and its queries aren't made yet
		int frame;
		const void *levelkey;
		int levelsize;
		TArray<FOccRegion> regions;
		TArray<int> noderegion;		// region that starts at this node, or -1
		TArray<int> subregion;		// region that starts at this subsector, or -1
		TArray<int> subinregion;	// region this subsector is in
		TArray<FOccPlanes> planes;	// to see which sectors moved
		TArray<bool> isheightsec;
		TArray<int> queue;			// regions to test after this frame's walk
		TArray<float> boxes;		// their vertices
		FOccPool pools[OCC_POOLS];
		int skipped, tested;		// statistics for the last walk
		float edges[4][4];			// of the view for this walk
		fixed_t x, y, z;			// view position for this walk
		float angle, pitch, fov;
		sector_t *viewsector;		// and where it was in the last walk
		fixed_t lastx, lasty, lastz;
		bool insolid;				// viewer is inside a floor or ceiling
		unsigned long long polykey;	// of the polyobjects' positions
		bool changed;				// view or level moved since the last walk
		int lastchange;				// frame when that last happened
		int latestreak;				// frames in a row in which the last frame's results were late
		unsigned int readyframes, resultframes;	// for gl_occlusion_info
		int scantic;				// gametic when the sectors were last looked at
		bool planesmoved;			// result of that
	};

	FOcclusion Occ;
}

//==========================================================================
//
// Regions for a new level
//
//==========================================================================

static int Occ_CountSubsectors(void *child, TArray<int> &counts)
{
	if ((size_t)child & 1) return 1;
	node_t *node = (node_t *)child;
	int n = Occ_CountSubsectors(node->children[0], counts) + Occ_CountSubsectors(node->children[1], counts);
	counts[node - nodes] = n;
	return n;
}

static void Occ_SectorRange(sector_t *sec, float &lo, float &hi)
{
	for (int i = 0; i < sec->linecount; i++)
	{
		line_t *l = sec->lines[i];
		vertex_t *v[2] = { l->v1, l->v2 };
		for (int j = 0; j < 2; j++)
		{
			const float f = FIXED2FLOAT(sec->floorplane.ZatPoint(v[j]));
			const float c = FIXED2FLOAT(sec->ceilingplane.ZatPoint(v[j]));
			if (f < lo) lo = f;
			if (c > hi) hi = c;
		}
	}
	if (sec->GetTexture(sector_t::ceiling) == skyflatnum)
	{
		// Sky walls go up from the ceiling.
		hi += 160;
	}
}

static void Occ_AddSubsector(int r, subsector_t *sub)
{
	FOccRegion &reg = Occ.regions[r];
	Occ.subinregion[sub - subsectors] = r;
	for (DWORD j = 0; j < sub->numlines; j++)
	{
		vertex_t *v = sub->firstline[j].v1;
		if (v->x < reg.box[BOXLEFT]) reg.box[BOXLEFT] = v->x;
		if (v->x > reg.box[BOXRIGHT]) reg.box[BOXRIGHT] = v->x;
		if (v->y < reg.box[BOXBOTTOM]) reg.box[BOXBOTTOM] = v->y;
		if (v->y > reg.box[BOXTOP]) reg.box[BOXTOP] = v->y;
	}
	sector_t *secs[3] = { sub->sector, sub->render_sector, sub->sector != NULL ? sub->sector->heightsec : NULL };
	for (int i = 0; i < 3; i++)
	{
		sector_t *sec = secs[i];
		if (sec == NULL) continue;
		Occ_SectorRange(sec, reg.zmin, reg.zmax);
		if (sec->e->XFloor.ffloors.Size() > 0 || sec->portals[sector_t::floor] != NULL || sec->portals[sector_t::ceiling] != NULL)
		{
			reg.nevercull = true;
		}
	}
	if (sub->polys != NULL || (sub->hacked & 1) || sub->sector == NULL || sub->numlines < 3) reg.nevercull = true;
}

static void Occ_AddChild(int r, void *child)
{
	if ((size_t)child & 1)
	{
		Occ_AddSubsector(r, (subsector_t *)((BYTE *)child - 1));
	}
	else
	{
		node_t *node = (node_t *)child;
		Occ_AddChild(r, node->children[0]);
		Occ_AddChild(r, node->children[1]);
	}
}

static int Occ_NewRegion(void *child)
{
	FOccRegion reg;
	memset(&reg, 0, sizeof(reg));
	reg.box[BOXTOP] = reg.box[BOXRIGHT] = FIXED_MIN;
	reg.box[BOXBOTTOM] = reg.box[BOXLEFT] = FIXED_MAX;
	reg.zmin = 1e30f;
	reg.zmax = -1e30f;
	reg.resultframe = reg.queryframe = -0x3fffffff;
	const int r = Occ.regions.Push(reg);
	Occ_AddChild(r, child);
	if (Occ.regions[r].zmin > Occ.regions[r].zmax) Occ.regions[r].nevercull = true;
	return r;
}

// Called for children of nodes that are too large to be a region
static void Occ_MakeRegions(void *child, const TArray<int> &counts)
{
	if ((size_t)child & 1)
	{
		subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
		Occ.subregion[sub - subsectors] = Occ_NewRegion(child);
		return;
	}
	node_t *node = (node_t *)child;
	if (counts[node - nodes] <= OCC_REGION_SIZE)
	{
		Occ.noderegion[node - nodes] = Occ_NewRegion(child);
		return;
	}
	Occ_MakeRegions(node->children[0], counts);
	Occ_MakeRegions(node->children[1], counts);
}

static void Occ_CopyPlanes(int i)
{
	sector_t *sec = &sectors[i];
	FOccPlanes &c = Occ.planes[i];
	c.f[0] = sec->floorplane.a; c.f[1] = sec->floorplane.b; c.f[2] = sec->floorplane.c; c.f[3] = sec->floorplane.d;
	c.c[0] = sec->ceilingplane.a; c.c[1] = sec->ceilingplane.b; c.c[2] = sec->ceilingplane.c; c.c[3] = sec->ceilingplane.d;
}

static void Occ_NewLevel()
{
	Occ.levelkey = sectors;
	Occ.levelsize = numsectors + numsubsectors * 7 + numnodes * 13;
	Occ.regions.Clear();
	Occ.queue.Clear();
	Occ.noderegion.Resize(numnodes);
	Occ.subregion.Resize(numsubsectors);
	Occ.subinregion.Resize(numsubsectors);
	for (int i = 0; i < numnodes; i++) Occ.noderegion[i] = -1;
	for (int i = 0; i < numsubsectors; i++) Occ.subregion[i] = Occ.subinregion[i] = -1;
	for (int i = 0; i < OCC_POOLS; i++) Occ.pools[i].issued.Clear();
	Occ.planes.Resize(numsectors);
	Occ.isheightsec.Resize(numsectors);
	for (int i = 0; i < numsectors; i++)
	{
		Occ_CopyPlanes(i);
		Occ.isheightsec[i] = false;
	}
	for (int i = 0; i < numsectors; i++)
	{
		if (sectors[i].heightsec != NULL) Occ.isheightsec[sectors[i].heightsec - sectors] = true;
	}
	if (numnodes == 0 || numsubsectors < OCC_MIN_SUBSECTORS) return;
	TArray<int> counts;
	counts.Resize(numnodes);
	Occ_CountSubsectors(&nodes[numnodes - 1], counts);
	Occ_MakeRegions(&nodes[numnodes - 1], counts);
}

//==========================================================================
//
// Regions grow when their sectors move. They never shrink until the next
// level, which only makes them be seen a bit more often. Sectors only move
// in game tics, so they are only looked at once per tic. What's seen between
// tics is interpolated, up to one tic ahead of what was seen at the last
// look, so the regions grow a bit more than needed.
//
//==========================================================================

static void Occ_GrowRegions(sector_t *sec, float lo, float hi)
{
	for (int j = 0; j < sec->subsectorcount; j++)
	{
		const int r = Occ.subinregion[sec->subsectors[j] - subsectors];
		if (r < 0) continue;
		FOccRegion &reg = Occ.regions[r];
		if (lo < reg.zmin || hi > reg.zmax)
		{
			reg.zmin = MIN(reg.zmin, lo);
			reg.zmax = MAX(reg.zmax, hi);
			reg.hidden = false;		// the old box was too small
		}
	}
}

static bool Occ_UpdatePlanes()
{
	bool changed = false;
	for (int i = 0; i < numsectors; i++)
	{
		sector_t *sec = &sectors[i];
		const FOccPlanes &c = Occ.planes[i];
		if (c.f[0] == sec->floorplane.a && c.f[1] == sec->floorplane.b && c.f[2] == sec->floorplane.c && c.f[3] == sec->floorplane.d &&
			c.c[0] == sec->ceilingplane.a && c.c[1] == sec->ceilingplane.b && c.c[2] == sec->ceilingplane.c && c.c[3] == sec->ceilingplane.d)
		{
			continue;
		}
		Occ_CopyPlanes(i);
		changed = true;
		float lo = 1e30f, hi = -1e30f;
		Occ_SectorRange(sec, lo, hi);
		lo -= 64;
		hi += 64;
		Occ_GrowRegions(sec, lo, hi);
		if (Occ.isheightsec[i])
		{
			// Its planes can be shown in the sectors that use it.
			for (int k = 0; k < numsectors; k++)
			{
				if (sectors[k].heightsec == sec) Occ_GrowRegions(&sectors[k], lo, hi);
			}
		}
	}
	return changed;
}

static unsigned long long Occ_PolyKey()
{
	unsigned long long key = 0;
	for (int i = 0; i < po_NumPolyobjs; i++)
	{
		const FPolyObj &po = polyobjs[i];
		key = (key ^ (unsigned)po.StartSpot.x) * 0x100000001b3ULL;
		key = (key ^ (unsigned)po.StartSpot.y) * 0x100000001b3ULL;
		key = (key ^ (unsigned)po.angle) * 0x100000001b3ULL;
	}
	return key;
}

//==========================================================================
//
// Reads the results that the card has
//
//==========================================================================

static bool Occ_PoolReady(FOccPool &pool)
{
	// The card works through them in order, so if the last one is done, all are.
	GLuint avail = 0;
	glGetQueryObjectuiv(pool.queries[pool.issued.Size() - 1], GL_QUERY_RESULT_AVAILABLE, &avail);
	return avail != 0;
}

static void Occ_ApplyPool(FOccPool &pool, bool wait)
{
	const unsigned int n = pool.issued.Size();
	if (n == 0) return;
	if (!wait && !Occ_PoolReady(pool)) return;
	for (unsigned int i = 0; i < n; i++)
	{
		const FOccQuery &q = pool.issued[i];
		GLuint samples = 1;
		glGetQueryObjectuiv(pool.queries[i], GL_QUERY_RESULT, &samples);
		if (q.region >= (int)Occ.regions.Size()) continue;
		FOccRegion &reg = Occ.regions[q.region];
		if (pool.frame < reg.resultframe) continue;
		reg.resultframe = pool.frame;
		// If the near plane cut off the front of the box, only its back was tested.
		reg.hidden = samples == 0 && !q.nearclip;
		reg.cut = q.cut;
		if (q.cut) memcpy(reg.edges, pool.edges, sizeof(reg.edges));
		memcpy(reg.tested, q.tested, sizeof(reg.tested));
		reg.testx = q.x;
		reg.testy = q.y;
		reg.testz = q.z;
	}
	pool.issued.Clear();
}

static void Occ_ReadResults()
{
	// While the view moves, only the last frame's results are used. They
	// were sent to the card in the middle of that frame, so they are normally
	// done by now. If the card is that far behind, wait for them a little.
	// If they keep being late, don't wait anymore, but try again now and then.
	FOccPool &last = Occ.pools[(Occ.frame + OCC_POOLS - 1) % OCC_POOLS];
	if (last.issued.Size() > 0)
	{
		bool ready = Occ_PoolReady(last);
		if (!ready && (Occ.latestreak < 8 || (Occ.frame & 63) == 0))
		{
			const auto start = std::chrono::steady_clock::now();
			while (!(ready = Occ_PoolReady(last)) && std::chrono::steady_clock::now() - start < std::chrono::microseconds(OCC_WAIT_US))
			{
			}
		}
		Occ.latestreak = ready ? 0 : Occ.latestreak + 1;
		Occ.readyframes += ready;
		Occ.resultframes++;
	}
	for (int k = 1; k <= OCC_POOLS; k++)
	{
		// oldest first. The pool of this frame is used again after this, so it must be read now.
		Occ_ApplyPool(Occ.pools[(Occ.frame + k) % OCC_POOLS], k == OCC_POOLS);
	}
}

//==========================================================================
//
// For each walk
//
//==========================================================================

//==========================================================================
//
// The left, right, bottom and top edges of the current view as planes in
// GL coordinates (x, height, y), with their normals pointing into the view.
//
//==========================================================================

static void Occ_GetViewMatrix(float *m)
{
	float mv[16], pr[16];
	glGetFloatv(GL_MODELVIEW_MATRIX, mv);
	glGetFloatv(GL_PROJECTION_MATRIX, pr);
	for (int c = 0; c < 4; c++)
	{
		for (int r = 0; r < 4; r++)
		{
			m[c * 4 + r] = pr[0 * 4 + r] * mv[c * 4 + 0] + pr[1 * 4 + r] * mv[c * 4 + 1] + pr[2 * 4 + r] * mv[c * 4 + 2] + pr[3 * 4 + r] * mv[c * 4 + 3];
		}
	}
}

static void Occ_GetEdges(const float *m, float edges[4][4])
{
	for (int i = 0; i < 4; i++)
	{
		const int row = i >> 1;
		const float sign = (i & 1) ? -1.f : 1.f;
		float len = 0;
		for (int k = 0; k < 4; k++)
		{
			edges[i][k] = m[k * 4 + 3] + sign * m[k * 4 + row];
			if (k < 3) len += edges[i][k] * edges[i][k];
		}
		len = len > 0 ? 1.f / sqrtf(len) : 0;
		for (int k = 0; k < 4; k++) edges[i][k] *= len;
	}
}

// True if no edge of the view that cut the tested box has moved further out over it.
static bool Occ_EdgesStillValid(const FOccRegion &reg)
{
	for (int i = 0; i < 4; i++)
	{
		if (!(reg.cut & (1 << i))) continue;
		const float *o = reg.edges[i], *n = Occ.edges[i];
		for (int k = 0; k < 8; k++)
		{
			const float x = reg.tested[(k & 1) ? 3 : 0], y = reg.tested[(k & 4) ? 4 : 1], z = reg.tested[(k & 2) ? 5 : 2];
			const float dn = n[0] * x + n[1] * y + n[2] * z + n[3];
			const float dold = o[0] * x + o[1] * y + o[2] * z + o[3];
			if (dn > dold + 0.01f) return false;
		}
	}
	return true;
}

// True if the viewer went through a wall, a closed door or a middle texture
// (with noclip, or a camera that moves like that) on its way from the last
// position.
static bool Occ_ThroughWall(sector_t *sec, double x0, double y0, double x1, double y1)
{
	for (int i = 0; i < sec->linecount; i++)
	{
		line_t *l = sec->lines[i];
		const double ax = FIXED2DBL(l->v1->x), ay = FIXED2DBL(l->v1->y);
		const double bx = FIXED2DBL(l->v2->x), by = FIXED2DBL(l->v2->y);
		// Do the two segments cross?
		const double d1 = (bx - ax) * (y0 - ay) - (by - ay) * (x0 - ax);
		const double d2 = (bx - ax) * (y1 - ay) - (by - ay) * (x1 - ax);
		if ((d1 > 0) == (d2 > 0)) continue;
		const double d3 = (x1 - x0) * (ay - y0) - (y1 - y0) * (ax - x0);
		const double d4 = (x1 - x0) * (by - y0) - (y1 - y0) * (bx - x0);
		if ((d3 > 0) == (d4 > 0)) continue;
		if (l->backsector == NULL) return true;
		// A middle texture hides what's behind it, too.
		for (int side = 0; side < 2; side++)
		{
			if (l->sidedef[side] != NULL && l->sidedef[side]->GetTexture(side_t::mid).isValid()) return true;
		}
		sector_t *f = l->frontsector, *b = l->backsector;
		const fixed_t top = MIN(MIN(f->ceilingplane.ZatPoint(l->v1), b->ceilingplane.ZatPoint(l->v1)), MIN(f->ceilingplane.ZatPoint(l->v2), b->ceilingplane.ZatPoint(l->v2)));
		const fixed_t bottom = MAX(MAX(f->floorplane.ZatPoint(l->v1), b->floorplane.ZatPoint(l->v1)), MAX(f->floorplane.ZatPoint(l->v2), b->floorplane.ZatPoint(l->v2)));
		if (top <= bottom) return true;
	}
	return false;
}

static void Occ_BeginWalk()
{
	Occ.active = false;
	if (!gl_occlusion || !gl_OcclusionMainView || walkportal != NULL || GLPortal::GetRecursion() != 0 || !(gl.flags & RFL_OCCLUSION_QUERY)) return;
	if (Occ.levelkey != (void *)sectors || Occ.levelsize != numsectors + numsubsectors * 7 + numnodes * 13) Occ_NewLevel();
	if (Occ.regions.Size() == 0) return;
	Occ.skipped = 0;
	if (occ_forget)
	{
		occ_forget = false;
		for (unsigned int i = 0; i < Occ.regions.Size(); i++) Occ.regions[i].hidden = false;
	}

	// A second walk in the same frame (the other eye in stereo 3D) uses the same results.
	if (!Occ.walked)
	{
		Occ.frame++;
		Occ_ReadResults();
		if (Occ.scantic != gametic)
		{
			Occ.scantic = gametic;
			Occ.planesmoved = Occ_UpdatePlanes();
		}
		const bool moved = Occ.planesmoved;
		const unsigned long long polykey = Occ_PolyKey();
		const float angle = (float)(viewangle * (360.0 / 4294967296.0));
		const float pitch = GLRenderer->mAngles.Pitch.Degrees;
		Occ.changed = moved || polykey != Occ.polykey || viewx != Occ.x || viewy != Occ.y || viewz != Occ.z ||
			angle != Occ.angle || pitch != Occ.pitch || GLRenderer->mCurrentFoV != Occ.fov;
		Occ.angle = angle;
		Occ.pitch = pitch;
		Occ.fov = GLRenderer->mCurrentFoV;
		float m[16];
		Occ_GetViewMatrix(m);
		Occ_GetEdges(m, Occ.edges);

		// Through a wall: nothing that was hidden is known to be hidden now.
		sector_t *viewsector = R_PointInSubsector(viewx, viewy)->sector;
		// The same if the viewer is or was inside the floor or ceiling, or
		// jumped further than anything walks or falls in one frame (teleports).
		const bool insolid = viewz <= viewsector->floorplane.ZatPoint(viewx, viewy) || viewz >= viewsector->ceilingplane.ZatPoint(viewx, viewy);
		const double jx = FIXED2DBL(viewx - Occ.lastx), jy = FIXED2DBL(viewy - Occ.lasty), jz = FIXED2DBL(viewz - Occ.lastz);
		bool through = insolid || Occ.insolid || jx * jx + jy * jy > OCC_JUMP * OCC_JUMP || fabs(jz) > OCC_JUMP_Z;
		if (!through && Occ.viewsector != NULL && (viewx != Occ.lastx || viewy != Occ.lasty))
		{
			const double x0 = FIXED2DBL(Occ.lastx), y0 = FIXED2DBL(Occ.lasty), x1 = FIXED2DBL(viewx), y1 = FIXED2DBL(viewy);
			through = Occ_ThroughWall(Occ.viewsector, x0, y0, x1, y1) || (viewsector != Occ.viewsector && Occ_ThroughWall(viewsector, x0, y0, x1, y1));
		}
		Occ.insolid = insolid;
		if (through)
		{
			for (unsigned int i = 0; i < Occ.regions.Size(); i++) Occ.regions[i].hidden = false;
		}
		Occ.viewsector = viewsector;
		Occ.lastx = viewx;
		Occ.lasty = viewy;
		Occ.lastz = viewz;
		if (Occ.changed) Occ.lastchange = Occ.frame;
		Occ.polykey = polykey;
		Occ.x = viewx;
		Occ.y = viewy;
		Occ.z = viewz;
		Occ.queue.Clear();
	}
	Occ.active = true;
	Occ.walked = true;
}

static inline bool Occ_ViewerInside(const FOccRegion &reg)
{
	const double grow = OCC_GROW * FRACUNIT;
	return viewx > reg.box[BOXLEFT] - grow && viewx < reg.box[BOXRIGHT] + grow &&
		viewy > reg.box[BOXBOTTOM] - grow && viewy < reg.box[BOXTOP] + grow;
}

// True if the region that starts with this child can be skipped
static bool Occ_Skip(int r)
{
	if (r < 0) return false;
	FOccRegion &reg = Occ.regions[r];
	if (reg.nevercull) return false;
	if (Occ_ViewerInside(reg))
	{
		reg.hidden = false;
		return false;
	}
	// Only a result from the last frame counts, or one made since nothing
	// changed. With older ones, what came into view in the meantime would show
	// up late, for as many frames as the result is old.
	bool hidden = reg.hidden && (reg.resultframe == Occ.frame - 1 || reg.resultframe >= Occ.lastchange);
	if (hidden)
	{
		const double dx = FIXED2FLOAT(viewx) - reg.testx, dy = FIXED2FLOAT(viewy) - reg.testy, dz = FIXED2FLOAT(viewz) - reg.testz;
		if (dx*dx + dy*dy + dz*dz > OCC_MOVE * OCC_MOVE) hidden = false;
		else if (reg.cut && !Occ_EdgesStillValid(reg)) hidden = false;
	}
	// Hidden ones are tested in every frame where something changed, also when
	// their last result can't be used, so that it can be used again in the
	// next frame. The others now and then, a few in each frame.
	if ((reg.hidden && Occ.changed) || Occ.frame - reg.queryframe > 2 * OCC_RETEST || (Occ.frame + r) % OCC_RETEST == 0)
	{
		if (reg.queryframe != Occ.frame)
		{
			reg.queryframe = Occ.frame;
			Occ.queue.Push(r);
		}
	}
	if (hidden) Occ.skipped++;
	return hidden;
}

// A skipped region still hides what's behind it from the clipper, like it
// would have if it had been walked. Otherwise the walk would go on to all
// that's behind it in the frame where it's first skipped. Only one-sided
// walls are used for this: it's much cheaper than the whole walk. Its lines
// are still marked on the automap like the walk marks them.
static void Occ_ClipOnly(void *child)
{
	while (!((size_t)child & 1))
	{
		node_t *bsp = (node_t *)child;
		int side = R_PointOnSide(viewx, viewy, bsp);
		if (clipper.CheckBox(bsp->bbox[side])) Occ_ClipOnly(bsp->children[side]);
		side ^= 1;
		if (!clipper.CheckBox(bsp->bbox[side])) return;
		child = bsp->children[side];
	}
	subsector_t *sub = (subsector_t *)((BYTE *)child - 1);
	for (DWORD i = 0; i < sub->numlines; i++)
	{
		seg_t *seg = &sub->firstline[i];
		const angle_t startAngle = WalkClipAngle(seg->v2);
		const angle_t endAngle = WalkClipAngle(seg->v1);
		if (startAngle - endAngle < ANGLE_180) continue;	// back side
		if (!clipper.SafeCheckRange(startAngle, endAngle)) continue;
		sub->flags |= SSECF_DRAWN;
		if (seg->sidedef == NULL) continue;
		seg->linedef->flags |= ML_MAPPED;
		if (seg->backsector == NULL) clipper.SafeAddClipRange(startAngle, endAngle);
	}
}

static inline bool Occ_SkipChild(void *child)
{
	if (!Occ.active) return false;
	const int r = ((size_t)child & 1) ? Occ.subregion[(subsector_t *)((BYTE *)child - 1) - subsectors] : Occ.noderegion[(node_t *)child - nodes];
	if (!Occ_Skip(r)) return false;
	Occ_ClipOnly(child);
	return true;
}

//==========================================================================
//
// Draws the boxes of the queued regions with their queries. Called after
// the main view's opaque geometry has been drawn.
//
//==========================================================================

void gl_OcclusionQueries()
{
	if (!Occ.walked) return;
	Occ.walked = false;
	if (Occ.queue.Size() == 0) return;

	FOccPool &pool = Occ.pools[Occ.frame % OCC_POOLS];
	Occ_ApplyPool(pool, true);	// normally empty already
	pool.frame = Occ.frame;
	if (pool.queries.Size() < Occ.queue.Size())
	{
		const unsigned int old = pool.queries.Size();
		pool.queries.Resize(Occ.queue.Size());
		glGenQueries(Occ.queue.Size() - old, &pool.queries[old]);
	}

	// The view, to find out which edges of it cut the boxes
	float m[16];
	Occ_GetViewMatrix(m);
	Occ_GetEdges(m, pool.edges);

	gl_Batch.Flush();
	const bool batch = gl_Batch.IsActive();
	if (batch) gl_Batch.End();

	gl_RenderState.EnableTexture(false);
	gl_RenderState.EnableFog(false);
	gl_RenderState.EnableAlphaTest(false);
	gl_RenderState.Apply();
	GLint depthfunc;
	GLboolean depthmask;
	glGetIntegerv(GL_DEPTH_FUNC, &depthfunc);
	glGetBooleanv(GL_DEPTH_WRITEMASK, &depthmask);
	const bool stencil = !!glIsEnabled(GL_STENCIL_TEST);
	const bool cull = !!glIsEnabled(GL_CULL_FACE);
	const bool depthtest = !!glIsEnabled(GL_DEPTH_TEST);
	if (stencil) glDisable(GL_STENCIL_TEST);
	if (cull) glDisable(GL_CULL_FACE);
	if (!depthtest) glEnable(GL_DEPTH_TEST);
	glColorMask(0, 0, 0, 0);
	glDepthMask(GL_FALSE);
	glDepthFunc(GL_LEQUAL);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glEnableClientState(GL_VERTEX_ARRAY);

	static const int faces[36] =
	{
		0,1,3, 0,3,2,  4,6,7, 4,7,5,	// bottom, top
		0,4,5, 0,5,1,  2,3,7, 2,7,6,	// sides
		0,2,6, 0,6,4,  1,5,7, 1,7,3,
	};
	TArray<float> &verts = Occ.boxes;
	verts.Resize(Occ.queue.Size() * 36 * 3);
	const float vx = FIXED2FLOAT(viewx), vy = FIXED2FLOAT(viewy), vz = FIXED2FLOAT(viewz);
	for (unsigned int i = 0; i < Occ.queue.Size(); i++)
	{
		const FOccRegion &reg = Occ.regions[Occ.queue[i]];
		// What's hidden behind something close to the viewer can be seen after
		// a small move, so the boxes grow with their distance: something must
		// hide a region and a border around it of about OCC_MARGIN radians.
		const float left = FIXED2FLOAT(reg.box[BOXLEFT]), right = FIXED2FLOAT(reg.box[BOXRIGHT]);
		const float bottom = FIXED2FLOAT(reg.box[BOXBOTTOM]), top = FIXED2FLOAT(reg.box[BOXTOP]);
		const float dx = MAX(MAX(left - vx, vx - right), 0.f), dy = MAX(MAX(bottom - vy, vy - top), 0.f), dz = MAX(MAX(reg.zmin - vz, vz - reg.zmax), 0.f);
		const float grow = float(OCC_GROW + OCC_MARGIN * sqrtf(dx * dx + dy * dy + dz * dz));
		float c[8][3];
		unsigned char cut = 0;
		bool nearclip = false;
		for (int k = 0; k < 8; k++)
		{
			// GL order: x, height, y
			c[k][0] = (k & 1) ? right + grow : left - grow;
			c[k][2] = (k & 2) ? top + grow : bottom - grow;
			c[k][1] = (k & 4) ? reg.zmax + MAX<float>(grow, OCC_GROW_UP) : reg.zmin - grow;
			const float cx = m[0] * c[k][0] + m[4] * c[k][1] + m[8] * c[k][2] + m[12];
			const float cy = m[1] * c[k][0] + m[5] * c[k][1] + m[9] * c[k][2] + m[13];
			const float cz = m[2] * c[k][0] + m[6] * c[k][1] + m[10] * c[k][2] + m[14];
			const float cw = m[3] * c[k][0] + m[7] * c[k][1] + m[11] * c[k][2] + m[15];
			if (!(cw > 0 && cz >= -cw)) nearclip = true;
			if (cx < -cw) cut |= 1;
			if (cx > cw) cut |= 2;
			if (cy < -cw) cut |= 4;
			if (cy > cw) cut |= 8;
		}
		float *v = &verts[i * 36 * 3];
		for (int k = 0; k < 36; k++)
		{
			v[k * 3 + 0] = c[faces[k]][0];
			v[k * 3 + 1] = c[faces[k]][1];
			v[k * 3 + 2] = c[faces[k]][2];
		}
		// What's seen from inside a floor or ceiling is not what's seen from the room.
		if (Occ.insolid) nearclip = true;
		FOccQuery q = { Occ.queue[i], cut, nearclip, vx, vy, vz, { c[0][0], c[0][1], c[0][2], c[7][0], c[7][1], c[7][2] } };
		pool.issued.Push(q);
	}
	glVertexPointer(3, GL_FLOAT, 0, &verts[0]);
	for (unsigned int i = 0; i < Occ.queue.Size(); i++)
	{
		glBeginQuery(GL_SAMPLES_PASSED, pool.queries[i]);
		glDrawArrays(GL_TRIANGLES, i * 36, 36);
		glEndQuery(GL_SAMPLES_PASSED);
	}
	Occ.tested = Occ.queue.Size();
	Occ.queue.Clear();
	glFlush();	// so that the card starts on them now and not only at the end of the frame

	glDisableClientState(GL_VERTEX_ARRAY);
	GLRenderer->mVBO->BindVBO();	// the rest of the renderer expects it
	glDepthFunc(depthfunc);
	glDepthMask(depthmask);
	glColorMask(1, 1, 1, 1);
	if (stencil) glEnable(GL_STENCIL_TEST);
	if (cull) glEnable(GL_CULL_FACE);
	if (!depthtest) glDisable(GL_DEPTH_TEST);
	// As RenderScene leaves them
	gl_RenderState.EnableTexture(true);
	gl_RenderState.EnableFog(true);
	gl_RenderState.EnableAlphaTest(true);
	if (batch) gl_Batch.Begin();
}

void gl_ResetOcclusion()
{
	Occ.levelkey = NULL;
	Occ.walked = Occ.active = false;
	Occ.changed = true;
	Occ.scantic = -1;
	Occ.viewsector = NULL;
}

CCMD(gl_occlusion_info)
{
	unsigned int hidden = 0, never = 0;
	for (unsigned int i = 0; i < Occ.regions.Size(); i++)
	{
		if (Occ.regions[i].nevercull) never++;
		else if (Occ.regions[i].hidden && (Occ.regions[i].resultframe == Occ.frame - 1 || Occ.regions[i].resultframe >= Occ.lastchange)) hidden++;
	}
	Printf("Occlusion culling %s: %u regions (%u never skipped), %u hidden, last frame skipped %d and tested %d\n",
		gl_occlusion && (gl.flags & RFL_OCCLUSION_QUERY) ? "on" : "off", Occ.regions.Size(), never, hidden, Occ.skipped, Occ.tested);
	if (Occ.resultframes > 0)
	{
		Printf("The card had the last frame's results in time in %u of %u frames since the last check\n", Occ.readyframes, Occ.resultframes);
	}
	Occ.readyframes = Occ.resultframes = 0;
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
		if (!Occ_SkipChild(bsp->children[side])) RenderBSPNode (bsp->children[side]);

		// Possibly divide back space (away from the viewer).
		side ^= 1;

		// It is not necessary to use the slower precise version here
		if (!clipper.CheckBox(bsp->bbox[side]))
		{
			if (!(gl_drawinfo->no_renderflags[bsp-nodes] & SSRF_SEEN))
				return;
		}

		node = bsp->children[side];
		if (Occ_SkipChild(node)) return;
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
	Occ_BeginWalk();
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
