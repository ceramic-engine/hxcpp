#include <hxcpp.h>

#include <hx/GC.h>
#include <hx/Memory.h>
#include <hx/Thread.h>
#include <hx/thread/Thread.hpp>
#include "../Hash.h"
#include "GcRegCapture.h"
#include <hx/Unordered.h>
#include <mutex>
#include <thread>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <condition_variable>

#ifdef __EMSCRIPTEN__
   #include <emscripten/stack.h>
   #ifdef HXCPP_SINGLE_THREADED_APP
      // Use provided tools to measure stack extent
      #define HXCPP_EXPLICIT_STACK_EXTENT
   #endif
#endif

#include <string>
#include <stdlib.h>


static bool sgIsCollecting = false;

namespace hx
{
   int gByteMarkID = 0x10;
   int gRememberedByteMarkID = 0x10 | HX_GC_REMEMBERED;


int gFastPath = 0;
int gSlowPath = 0;


}

using hx::gByteMarkID;
using hx::gRememberedByteMarkID;


namespace hx
{
#ifdef HXCPP_GC_DEBUG_ALWAYS_MOVE

enum { gAlwaysMove = true };
typedef hx::UnorderedSet<void *> PointerMovedSet;
HX_IMMORTAL_GLOBAL(PointerMovedSet, sgPointerMoved);

#else
enum { gAlwaysMove = false };
#endif
}

#ifdef ANDROID
#include <android/log.h>
#endif

#ifdef HX_WINDOWS
#include <windows.h>
#endif

#include <vector>
#include <algorithm>
#include <stdio.h>

#include <hx/QuickVec.h>

#ifdef HXCPP_GC_CONCURRENT
#include <atomic>
#include <chrono>
#endif

#ifdef HXCPP_TRACY
// Visualise GC activity in the tracy profiler:
//  red zones    = stop-the-world work (all mutators paused)
//  orange zones = concurrent collector work (mutators running)
//  yellow zones = mutators waiting on the collector
#include <hx/TelemetryTracy.h>
#define HX_GC_TRACY_ZONE_STW(name)        ZoneScopedNC(name, 0xbb3322)
#define HX_GC_TRACY_ZONE_CONCURRENT(name) ZoneScopedNC(name, 0xcc8833)
#define HX_GC_TRACY_ZONE_WAIT(name)       ZoneScopedNC(name, 0xaaaa33)
// Note: no ZoneText here - with HXCPP_TELEMETRY, nested telemetry zones sit
//  between a GC zone and any later text emission, and tracy rejects text
//  that does not target the innermost active zone.
#define HX_GC_TRACY_PLOT(name,val)        TracyPlot(name, val)
#define HX_GC_TRACY_THREAD(name)          tracy::SetThreadName(name)
#define HX_GC_TRACY_MESSAGE(msg)          TracyMessageL(msg)
#else
#define HX_GC_TRACY_ZONE_STW(name)
#define HX_GC_TRACY_ZONE_CONCURRENT(name)
#define HX_GC_TRACY_ZONE_WAIT(name)
#define HX_GC_TRACY_PLOT(name,val)
#define HX_GC_TRACY_THREAD(name)
#define HX_GC_TRACY_MESSAGE(msg)
#endif

// #define HXCPP_GC_BIG_BLOCKS


#ifndef __has_builtin
#define __has_builtin(x) 0
#endif
namespace {
void DebuggerTrap()
{
   static bool triggeredOnce = false;

   if (!triggeredOnce)
   {
      triggeredOnce = true;

      #if __has_builtin(__builtin_trap)
      __builtin_trap();
      #else
      *(int *)0=0;
      #endif
   }
}
}




static bool sgAllocInit = 0;
static bool sgInternalEnable = true;
static void *sgObject_root = 0;
// With virtual inheritance, stack pointers can point to the middle of an object
#ifdef _MSC_VER
// MSVC optimizes by taking the address of an initernal data member
static int sgCheckInternalOffset = sizeof(void *)*2;
static int sgCheckInternalOffsetRows = 1;
#else
static int sgCheckInternalOffset = 0;
static int sgCheckInternalOffsetRows = 0;
#endif

int gInAlloc = false;

// This is recalculated from the other parameters
static size_t sWorkingMemorySize          = 10*1024*1024;

#ifdef HXCPP_GC_MOVING
// Just not sure what this shold be
static size_t sgMaximumFreeSpace  = 1024*1024*1024;
#else
static size_t sgMaximumFreeSpace  = 1024*1024*1024;
#endif


// #define HXCPP_GC_DEBUG_LEVEL 1

#if HXCPP_GC_DEBUG_LEVEL>1
  #define PROFILE_COLLECT
  #if HXCPP_GC_DEBUG_LEVEL>2
     #define SHOW_FRAGMENTATION
     #if HXCPP_GC_DEBUG_LEVEL>3
        #define SHOW_MEM_EVENTS
     #endif
  #endif
#endif

// #define SHOW_FRAGMENTATION_BLOCKS
#if defined SHOW_FRAGMENTATION_BLOCKS
  #define SHOW_FRAGMENTATION
#endif

#define RECYCLE_LARGE

// HXCPP_GC_DYNAMIC_SIZE

//#define HXCPP_GC_SUMMARY
//#define PROFILE_COLLECT
//#define PROFILE_THREAD_USAGE
//#define HXCPP_GC_VERIFY
//#define HX_GC_VERIFY_ALLOC_START
//#define SHOW_MEM_EVENTS
//#define SHOW_MEM_EVENTS_VERBOSE
//#define SHOW_FRAGMENTATION
//
// Setting this can make it easier to reproduce this problem since it takes
//  the timing of the zeroing out of the equation
//#define HX_GC_ZERO_EARLY

// Setting this on windows64 will mean this objects are allocated in the same place,
//  which can make native debugging easier
//#define HX_GC_FIXED_BLOCKS
//
// If the problem happens on the same object, you can print info about the object
//  every collect so you can see where it goes wrong (usually requires HX_GC_FIXED_BLOCKS)
//#define HX_WATCH

#if defined(HXCPP_GC_VERIFY) && defined(HXCPP_GC_GENERATIONAL)
#define HX_GC_VERIFY_GENERATIONAL
#endif


#ifdef HX_WATCH
void *hxWatchList[] = {
  (void *)0x0000000100000200,
  (void *)0
};
bool hxInWatchList(void *watch)
{
   for(void **t = hxWatchList; *t; t++)
      if (*t==watch)
         return true;
   return false;
}
#endif

#ifdef HX_GC_FIXED_BLOCKS
#ifdef HX_WINDOWS
#include <Memoryapi.h>
#endif
#endif

#ifdef PROFILE_COLLECT
   #define HXCPP_GC_SUMMARY
#endif

#ifdef HX_GC_VERIFY_GENERATIONAL
static bool sGcVerifyGenerational = false;
#endif


#if HX_HAS_ATOMIC && (HXCPP_GC_DEBUG_LEVEL==0) && !defined(HXCPP_GC_VERIFY) && !defined(__EMSCRIPTEN__)
  #if defined(HX_MACOS) || defined(HX_WINDOWS) || defined(HX_LINUX) || defined(IPHONE) || defined(ANDROID)
  enum { MAX_GC_THREADS = 4 };
  #else
  enum { MAX_GC_THREADS = 2 };
  #endif
  
  // You can uncomment this for better call stacks if it crashes while collecting
  #define HX_MULTI_THREAD_MARKING
#else
  enum { MAX_GC_THREADS = 1 };
#endif

#ifdef PROFILE_THREAD_USAGE
static int sThreadMarkCountData[MAX_GC_THREADS+1];
static int sThreadArrayMarkCountData[MAX_GC_THREADS+1];
static int *sThreadMarkCount = sThreadMarkCountData + 1;
static int *sThreadArrayMarkCount = sThreadArrayMarkCountData + 1;
static int sThreadChunkPushCount;
static int sThreadChunkWakes;
static int sSpinCount = 0;
static int sThreadZeroWaits = 0;
static int sThreadZeroPokes = 0;
static int sThreadBlockZeroCount = 0;
static volatile int sThreadZeroMisses = 0;
#endif

enum { MARK_BYTE_MASK = 0x0f };
enum { FULL_MARK_BYTE_MASK = 0x3f };


enum
{
   MEM_INFO_USAGE = 0,
   MEM_INFO_RESERVED = 1,
   MEM_INFO_CURRENT = 2,
   MEM_INFO_LARGE = 3,
};

enum GcMode
{
   gcmFull,
   gcmGenerational,
};

#ifdef HXCPP_GC_CONCURRENT
// The write barriers must stay armed from the very start so a concurrent
//  cycle can always rely on a valid remembered set
static GcMode sGcMode = gcmGenerational;
#else
// Start with full gc - since all objects will be new
static GcMode sGcMode = gcmFull;
#endif



#ifndef HXCPP_GC_MOVING
  #ifdef HXCPP_GC_DEBUG_ALWAYS_MOVE
  #define HXCPP_GC_MOVING
  #endif
// Enable moving collector...
//#define HXCPP_GC_MOVING
#endif

// Allocate this many blocks at a time - this will increase memory usage % when rounding to block size must be done.
// However, a bigger number makes it harder to release blocks due to pinning
#define IMMIX_BLOCK_GROUP_BITS  5


#ifdef HXCPP_DEBUG
static hx::Object *gCollectTrace = 0;
static bool gCollectTraceDoPrint = false;
static int gCollectTraceCount = 0;
static int sgSpamCollects = 0;
#endif

#if defined(HXCPP_DEBUG) || defined(HXCPP_GC_DEBUG_ALWAYS_MOVE)
volatile int sgAllocsSinceLastSpam = 0;
#endif

#ifdef ANDROID
#define GCLOG(...) __android_log_print(ANDROID_LOG_INFO, "gclog", __VA_ARGS__)
#else
#define GCLOG printf
#endif

#ifdef PROFILE_COLLECT
   #define STAMP(t) double t = __hxcpp_time_stamp();
   #define MEM_STAMP(t) t = __hxcpp_time_stamp();
   static double sLastCollect = __hxcpp_time_stamp();
   static int sObjectMarks =0;
   static int sAllocMarks =0;

#else
   #define STAMP(t)
   #define MEM_STAMP(t)
#endif

#if defined(HXCPP_GC_SUMMARY) || defined(HXCPP_GC_DYNAMIC_SIZE)
struct ProfileCollectSummary
{
   enum { COUNT = 10 };
   double timeWindow[COUNT];
   int    windowIdx;
   double startTime;
   double lastTime;
   double totalCollecting;
   double maxStall;
   double spaceFactor;

   ProfileCollectSummary()
   {
      startTime = __hxcpp_time_stamp();
      lastTime = startTime;
      totalCollecting = 0;
      maxStall = 0;
      windowIdx = 0;
      spaceFactor = 1.0;
      for(int i=0;i<COUNT;i++)
         timeWindow[i] = 0.1;
   }
   ~ProfileCollectSummary()
   {
      #ifdef HXCPP_GC_SUMMARY
      double time = __hxcpp_time_stamp() - startTime;
      GCLOG("Total time     : %.2fms\n", time*1000.0);
      GCLOG("Collecting time: %.2fms\n", totalCollecting*1000.0);
      GCLOG("Max Stall time : %.2fms\n", maxStall*1000.0);
      if (time==0) time = 1;
      GCLOG(" Fraction      : %.2f%%\n",totalCollecting*100.0/time);

      #ifdef HXCPP_GC_DYNAMIC_SIZE
      GCLOG("Space factor   : %.2fx\n",spaceFactor);
      #endif
      #endif
   }

   void addTime(double inCollectStart)
   {
      double now = __hxcpp_time_stamp();
      double dt =  now-inCollectStart;
      if (dt>maxStall)
         maxStall = dt;
      totalCollecting += dt;
      #ifdef HXCPP_GC_DYNAMIC_SIZE
      double wholeTime = now - lastTime;
      if (wholeTime)
      {
         lastTime = now;
         double ratio = dt/wholeTime;
         windowIdx = (windowIdx +1)%COUNT;
         timeWindow[windowIdx] = ratio;
         double sum = 0;
         for(int i=0;i<COUNT;i++)
            sum += timeWindow[i];
         ratio = sum/COUNT;

         if (ratio<0.05)
         {
            if (spaceFactor>1.0)
            {
               spaceFactor -= 0.2;
               if (spaceFactor<1.0)
                  spaceFactor = 1.0;
            }
         }
         else if (ratio>0.12)
         {
            if (ratio>0.2)
               spaceFactor += 0.5;
            else
               spaceFactor += 0.2;

            if (spaceFactor>5.0)
               spaceFactor = 5.0;
         }
      }
      #endif
   }

};

static ProfileCollectSummary profileCollectSummary;
#define PROFILE_COLLECT_SUMMARY_START double collectT0 = __hxcpp_time_stamp();
#define PROFILE_COLLECT_SUMMARY_END profileCollectSummary.addTime(collectT0);

#else
#define PROFILE_COLLECT_SUMMARY_START 
#define PROFILE_COLLECT_SUMMARY_END
#endif



// TODO: Telemetry.h ?
#ifdef HXCPP_TELEMETRY
extern void __hxt_gc_realloc(void* old_obj, void* new_obj, int new_size);
extern void __hxt_gc_start();
extern void __hxt_gc_end();
extern void __hxt_gc_after_mark(int gByteMarkID, int markIdByte);
#endif

static int sgTimeToNextTableUpdate = 1;




std::recursive_mutex *gThreadStateChangeLock=nullptr;
std::mutex *gSpecialObjectLock=nullptr;

class LocalAllocator;
enum LocalAllocState { lasNew, lasRunning, lasStopped, lasWaiting, lasTerminal };


static void MarkLocalAlloc(LocalAllocator *inAlloc,hx::MarkContext *__inCtx);
#ifdef HXCPP_VISIT_ALLOCS
static void VisitLocalAlloc(LocalAllocator *inAlloc,hx::VisitContext *__inCtx);
#endif
static void WaitForSafe(LocalAllocator *inAlloc);
static void ReleaseFromSafe(LocalAllocator *inAlloc);
static void ClearPooledAlloc(LocalAllocator *inAlloc);
static void CollectFromThisThread(bool inMajor,bool inForceCompact);

namespace hx
{
int gPauseForCollect = 0x00000000;

StackContext *gMainThreadContext = 0;

unsigned int gImmixStartFlag[128];

int gMarkID = 0x10 << 24;
int gMarkIDWithContainer = (0x10 << 24) | IMMIX_ALLOC_IS_CONTAINER;

int gPrevByteMarkID = 0x2f;
unsigned int gPrevMarkIdMask = ((~0x2f000000) & 0x30000000) | HX_GC_CONST_ALLOC_BIT;




void ExitGCFreeZoneLocked();


DECLARE_FAST_TLS_DATA(StackContext, tlsStackContext);

#ifdef HXCPP_SCRIPTABLE
extern void scriptMarkStack(hx::MarkContext *);
#endif
}

//#define DEBUG_ALLOC_PTR ((char *)0xb68354)


#ifdef HX_WINDOWS
#define ZERO_MEM(ptr, n) ZeroMemory(ptr,n)
#else
#define ZERO_MEM(ptr, n) memset(ptr,0,n)
#endif


// ---  Internal GC - IMMIX Implementation ------------------------------



// Some inline implementations ...
// Use macros to allow for mark/move



/*
  IMMIX block size, and various masks for converting addresses

*/

#ifdef HXCPP_GC_BIG_BLOCKS
   #define IMMIX_BLOCK_BITS      16
   typedef unsigned int BlockIdType;
#else
   #define IMMIX_BLOCK_BITS      15
   typedef unsigned short BlockIdType;
#endif

#define IMMIX_BLOCK_SIZE        (1<<IMMIX_BLOCK_BITS)
#define IMMIX_BLOCK_OFFSET_MASK (IMMIX_BLOCK_SIZE-1)
#define IMMIX_BLOCK_BASE_MASK   (~(size_t)(IMMIX_BLOCK_OFFSET_MASK))
#define IMMIX_LINE_COUNT_BITS   (IMMIX_BLOCK_BITS-IMMIX_LINE_BITS)
#define IMMIX_LINES             (1<<IMMIX_LINE_COUNT_BITS)


#define IMMIX_HEADER_LINES      (IMMIX_LINES>>IMMIX_LINE_BITS)
#define IMMIX_USEFUL_LINES      (IMMIX_LINES - IMMIX_HEADER_LINES)

#define IMMIX_MAX_ALLOC_GROUPS_SIZE  (1<<IMMIX_BLOCK_GROUP_BITS)


// Every second line used
#define MAX_HOLES (IMMIX_USEFUL_LINES>>1)

/*

 IMMIX Alloc Header - 32 bits


 The header is placed in the 4 bytes before the object pointer, and it is placed there using a uint32.
 When addressed as the uint32, you can use the bitmasks below to extract the various data.

 The "mark id" can conveniently be interpreted as a byte, however the offsets well
  be different depending on whether the system is little endian or big endian.


  Little endian - lsb first

 7   0 15 8 23 16 31 24
 -----------------------
 |    |    |     | MID  | obj start here .....
 -----------------------



  Big endian - msb first

 31 24 23 16 15 8 7   0
 -----------------------
 |MID |    |     |      | obj start here .....
 -----------------------

MID = HX_ENDIAN_MARK_ID_BYTE = is measured from the object pointer
      HX_ENDIAN_MARK_ID_BYTE_HEADER = is measured from the header pointer (4 bytes before object)


*/

#define HX_ENDIAN_MARK_ID_BYTE_HEADER (HX_ENDIAN_MARK_ID_BYTE + 4)


// Used by strings
// HX_GC_CONST_ALLOC_BIT  0x80000000

//#define HX_GC_REMEMBERED          0x40000000
#define IMMIX_ALLOC_MARK_ID         0x3f000000
//#define IMMIX_ALLOC_IS_CONTAINER  0x00800000
//#define IMMIX_ALLOC_IS_PINNED     not used at object level
//#define HX_GX_STRING_EXTENDED     0x00200000
//#define HX_GC_STRING_HASH         0x00100000
// size will shift-right IMMIX_ALLOC_SIZE_SHIFT (6).  Low two bits are 0
#define IMMIX_ALLOC_SIZE_MASK       0x000fff00
#define IMMIX_ALLOC_ROW_COUNT       0x000000ff

#define IMMIX_HEADER_PRESERVE       0x00f00000


#define IMMIX_OBJECT_HAS_MOVED 0x000000fe


// Bigger than this, and they go in the large object pool
#define IMMIX_LARGE_OBJ_SIZE 4000
// The largest object size the size field of a block object header can hold
#define IMMIX_MAX_BLOCK_OBJ_SIZE (IMMIX_ALLOC_SIZE_MASK >> IMMIX_ALLOC_SIZE_SHIFT)

#ifdef allocString
#undef allocString
#endif


void CriticalGCError(const char *inMessage)
{
   // Can't perfrom normal handling because it needs the GC system
   #ifdef ANDROID
   __android_log_print(ANDROID_LOG_ERROR, "HXCPP", "Critical Error: %s", inMessage);
   #elif defined(HX_WINRT)
      WINRT_LOG("HXCPP Critical Error: %s\n", inMessage);
   #else
   printf("Critical Error: %s\n", inMessage);
   #endif

   DebuggerTrap();
}





enum AllocType { allocNone, allocString, allocObject, allocMarked };

// Allocation volume: the bytes of every hole handed to a local allocator
// (the whole hole counts, even when a collection happens before it is full)
// plus the large allocations. A cheap allocation-rate measure for benchmarks
// (memInfo 117); the inline bump allocation path is not touched.
static volatile size_t sgAllocationVolume = 0;
// Nursery fill (__hxcpp_gc_mem_info 118 and 119): the allocation volume and
// the room left for new objects (free lines plus allowed heap growth) at the
// end of the last collection that rebuilt the free lists. A minor collection
// happens about when the volume allocated since then reaches that room.
static size_t sgNurseryVolumeStart = 0;
static size_t sgNurseryCapacity = 0;
// Bytes of the objects in blocks found live by the last collection that
// counted them exactly (a full collection), for leak checks (memInfo 120)
static size_t sgLastFullLiveBytes = 0;

#ifdef HXCPP_GC_CONCURRENT

// ---  HXCPP_GC_CONCURRENT state --------------------------------------------
//
// Mostly-concurrent major collections.  A cycle is started inside the pause
//  of a normal generational (minor) collect:
//    - mark ids are flipped, so every existing object becomes "white"
//    - roots/statics/stacks are scanned and pushed (not recursed)
//    - gConcurrentGcMarkActive is set: write barriers switch to shading stored
//      values, allocation switches to allocate-black
//  A coordinator thread then drains the mark queue with the existing worker
//  pool while the mutators keep running, and finishes with a short
//  stop-the-world "remark" pause (root re-scan + residual queue + sweep prep).
//
// Row marks made by concurrent marking go to a "shadow" slab so that the
//  primary row marks - which allocation holes and lazy reclaim are computed
//  from - stay stable for the whole cycle.  They are copied into place
//  during the remark pause.

namespace hx { int gConcurrentGcMarkActive = 0; }

// Set while a cycle (concurrent mark + remark) is in flight.  Transitions
//  only happen while the world is stopped.
static volatile int sgConcurrentCycleActive = 0;
static volatile int sgConcurrentCycleGen = 0;
static volatile bool sgConcurrentAccelerate = false;
static bool sgConcurrentCoordinatorStarted = false;

static std::mutex *sgConcurrentLock = 0;
static std::condition_variable *sgConcurrentWake = 0;

static unsigned char *sgConcurrentShadowRows = 0;
static int sgConcurrentShadowCapacity = 0;

// Chunks of objects that need a consistent re-scan in the remark pause
static volatile hx::MarkChunk *sgConcurrentDirtyList = 0;

// Bumped in the remark pause: blocks claimed during the concurrent-sweep
//  window (epoch == current) have an ACTIVE owner; blocks still owned from
//  during the cycle (epoch < current) are stale and safe to recycle once
//  their shadow rows have been swapped in.
static volatile int sgConcurrentEpoch = 1;

static int sgConcurrentMarkThreads = 2;
static bool sgConcurrentHadFirstCollect = false;
// Heap may grow this far between collects (live bytes + nursery budget).
// Bigger budget = fewer minor collects; survivors, not nursery size, drive
//  the minor pause time, so this mostly trades memory for throughput.
static size_t sgConcurrentNurseryBudget = 32*1024*1024;
// Remark drain budget before resuming the world and retrying (final attempt
//  is unbounded)
static double sgConcurrentRemarkBudgetMs = 4.0;
static volatile size_t sgConcurrentGrowthCap = 0;

// Heap bound. Cycles still start as before (occupancy trigger, quick-start),
//  but the block heap never grows past a goal: sgHeapGoal = sgHeapFactor *
//  live + sgHeapMargin, live being the memory in use after the last cycle
//  (used lines plus large objects). Below the goal nothing changes. At the
//  goal, a cycle may only exceed it by a slack, then the allocating thread
//  waits for the cycle (it is asked to hurry) instead of growing the heap;
//  cycles start early enough (while the free list still holds what the last
//  cycles allocated) for that wait to stay rare. A heap well above its goal
//  (after a burst) gives empty block groups back. sgHeapFactor = 0: no bound.
static double sgHeapFactor = 2.0;
static size_t sgHeapMargin = 256*1024*1024;
static size_t sgHeapGoal = 0;
static size_t sgHeapLive = 0;
// Early start: the free space a cycle is expected to use before its publish
//  (twice what the recent cycles used, a slowly decaying maximum)
static size_t sgCycleReserve = 8*1024*1024;
static size_t sgCycleStartClaimedLines = 0;
static bool sgEarlyStartArmed = false;
// Free lines listed in the free block list, and those claimed since it was built
static volatile int sgFreeListLines = 0;
static volatile int sgFreeListClaimedLines = 0;
// Blocks added while a cycle was active
static int sgCycleGrownBlocks = 0;
// Allocations that waited for a cycle at the heap limit (memInfo 122)
static int sgHeapLimitWaits = 0;
// Release of empty block groups above the goal (memInfo 123: bytes released)
static bool sgHeapRelease = true;
static size_t sgHeapReleasedBytes = 0;
static bool sgConcurrentVerbose = false;
// DIAG: mark-completeness verifier. When enabled (env HXCPP_GC_CONCURRENT_VERIFY),
// the final remark pause runs a second full mark from all roots. In a correct
// collector this marks nothing new; any object it has to mark was left white by
// the concurrent pass = a live-but-missed object (the source of cppia UAFs).
// The second pass logs such objects (and marks them, which also averts the
// crash). sInConcurrentVerifyPass is set only during that second pass.
static bool sgConcurrentVerify = false; // DIAG tool: enable with env HXCPP_GC_CONCURRENT_VERIFY
static volatile bool sInConcurrentVerifyPass = false;
static FILE *sgConcurrentVerifyFile = 0;
static int sgConcurrentVerifyCount = 0;
static void ConcurrentVerifyReport(hx::Object *inPtr)
{
   if (!sgConcurrentVerifyFile) sgConcurrentVerifyFile = fopen("/tmp/cppia_gcmiss.log", "w");
   if (!sgConcurrentVerifyFile || sgConcurrentVerifyCount >= 800) return;
   const char *cls = "?";
   #if (HXCPP_API_LEVEL>=330)
   hx::Class c = inPtr->__GetClass();
   if (c.mPtr && c->mName.raw_ptr())
      cls = c->mName.utf8_str();
   #endif
   fprintf(sgConcurrentVerifyFile, "#%d MISSED-OBJ %p class=%s\n", sgConcurrentVerifyCount++, (void*)inPtr, cls);
   fflush(sgConcurrentVerifyFile);
}
static void ConcurrentVerifyReportRaw(void *inPtr, int inSize)
{
   if (!sgConcurrentVerifyFile) sgConcurrentVerifyFile = fopen("/tmp/cppia_gcmiss.log", "w");
   if (!sgConcurrentVerifyFile || sgConcurrentVerifyCount >= 800) return;
   fprintf(sgConcurrentVerifyFile, "#%d MISSED-RAW %p size=%d\n", sgConcurrentVerifyCount++, inPtr, inSize);
   fflush(sgConcurrentVerifyFile);
}
// Set during the remark pause: per-block jobs copy shadow row marks into
//  place before counting/reclaiming
static bool sgConcurrentSwapShadow = false;
// Shadow slab already zeroed (by the coordinator, while idle)
static bool sgConcurrentShadowZeroed = false;

// Pause/cycle statistics (milliseconds)
static volatile int sgConcurrentCycleCount = 0;
static double sgConcurrentLastRemarkMs = 0;
static double sgConcurrentMaxRemarkMs = 0;
static double sgConcurrentLastCycleMs = 0;
static double sgConcurrentLastPublishMs = 0;
static double sgConcurrentMaxPublishMs = 0;
// Stop-the-world pause statistics of the collections run by a mutator
// thread (Collect): minor (generational) and full. Read through
// __hxcpp_gc_mem_info 107..116.
static double sgMinorPauseCount = 0;
static double sgMinorLastMs = 0;
static double sgMinorMaxMs = 0;
static double sgMinorTotalMs = 0;
static double sgMinorStopMs = 0;
static double sgMinorMarkMs = 0;
static double sgMinorSweepPrepMs = 0;
static double sgMinorCycleStartMs = 0;
static double sgFullPauseCount = 0;
static double sgFullTotalMs = 0;
static double sgConcurrentTriggerRatio = 0.7;

// Work distribution for tpjClearRemembered: a snapshot of the remembered-set
// chunk list, claimed chunk by chunk with an atomic cursor. Only touched
// while the world is stopped (quick-start pause), before the cycle starts,
// so the pool is idle and the list is stable.
HX_IMMORTAL(std::vector<hx::MarkChunk *>, sgClearRememberedChunks);
static volatile int sgClearRememberedIndex = 0;

static inline unsigned char *ConcurrentShadowRow(size_t inPtr)
{
   int blockId = *(BlockIdType *)(inPtr & IMMIX_BLOCK_BASE_MASK);
   return sgConcurrentShadowRows + (size_t)blockId*IMMIX_LINES +
            ((inPtr & IMMIX_BLOCK_OFFSET_MASK)>>IMMIX_LINE_BITS);
}

static inline unsigned char ConcurrentAtomicOrByte(volatile unsigned char *ioPtr, unsigned char inBits)
{
   #ifdef _MSC_VER
   return (unsigned char)_InterlockedOr8((volatile char *)ioPtr, (char)inBits);
   #else
   return __atomic_fetch_or(ioPtr, inBits, __ATOMIC_RELAXED);
   #endif
}

static void ConcurrentGcWaitForCycle(bool inLocked);

#endif // HXCPP_GC_CONCURRENT

struct BlockDataInfo *gBlockStack = 0;
typedef hx::QuickVec<hx::Object *> ObjectStack;

HX_IMMORTAL(std::mutex, sThreadPoolLock);

// For threaded marking/block reclaiming
static unsigned int sRunningThreads = 0;
static unsigned int sAllThreads = 0;
static bool sLazyThreads = false;
static bool sThreadPoolInit = false;

enum ThreadPoolJob
{
   tpjNone,
   tpjMark,
   tpjClearRemembered,
   tpjReclaim,
   tpjReclaimFull,
   tpjCountRows,
   tpjAsyncZero,
   tpjAsyncZeroJit,
   tpjGetStats,
   tpjVisitBlocks,
};

int sgThreadCount = 0;
static ThreadPoolJob sgThreadPoolJob = tpjNone;
static bool sgThreadPoolAbort = false;

// Pthreads enters the sleep state while holding a mutex, so it no cost to update
//  the sleeping state and thereby avoid over-signalling the condition
bool                         sThreadSleeping[MAX_GC_THREADS];
std::condition_variable_any* sThreadWake[MAX_GC_THREADS];
bool                         sThreadJobDoneSleeping = false;
std::condition_variable_any* sThreadJobDone;


static inline void SignalThreadPool(std::condition_variable_any* ioSignal, bool sThreadSleeping)
{
    if (sThreadSleeping)
        ioSignal->notify_one();
}

static void wakeThreadLocked(int inThreadId)
{
   sRunningThreads |= (1<<inThreadId);
   sLazyThreads = sRunningThreads != sAllThreads;
   SignalThreadPool(sThreadWake[inThreadId],sThreadSleeping[inThreadId]);
}

union BlockData
{
   // First 2/4 bytes are not needed for row markers (first 2/4 rows are for flags)
   BlockIdType mId;

   // First 2/4 rows contain a byte-flag-per-row 
   unsigned char  mRowMarked[IMMIX_LINES];
   // Row data as union - don't use first 2/4 rows
   unsigned char  mRow[IMMIX_LINES][IMMIX_LINE_LEN];

};

struct BlockDataStats
{
   void clear() { ZERO_MEM(this, sizeof(BlockDataStats)); }
   void add(const BlockDataStats &inOther)
   {
      rowsInUse += inOther.rowsInUse;
      bytesInUse += inOther.bytesInUse;
      emptyBlocks += inOther.emptyBlocks;
      fraggedBlocks += inOther.fraggedBlocks;
      fragScore += inOther.fragScore;
      fraggedRows += inOther.fraggedRows;
   }

   int rowsInUse;
   size_t bytesInUse;
   int emptyBlocks;
   int fragScore;
   int fraggedBlocks;
   int fraggedRows;
};

static BlockDataStats sThreadBlockDataStats[MAX_GC_THREADS];
#ifdef HXCPP_VISIT_ALLOCS
static hx::VisitContext *sThreadVisitContext = 0;
#endif
   


namespace hx { void MarkerReleaseWorkerLocked(); }




struct GroupInfo
{
   int  blocks;
   char *alloc;

   bool pinned;
   bool isEmpty;
   // Heap bound: chosen for release (ReleaseEmptyGroupsAbove)
   bool release;
   int  usedBytes;
   int  usedSpace;

   void clear()
   {
      pinned = false;
      usedBytes = 0;
      usedSpace = 0;
      isEmpty = true;
      release = false;
   }
   int getMoveScore()
   {
      return pinned ?  0 : usedSpace-usedBytes;
   }

};
 
HX_IMMORTAL_GLOBAL(hx::QuickVec<GroupInfo>, gAllocGroups);



struct HoleRange
{
   unsigned short start;
   unsigned short length;
};


hx::QuickVec<struct BlockDataInfo *> *gBlockInfo = 0;
static int gBlockInfoEmptySlots = 0;

#define FRAG_THRESH 14

#define ZEROED_NOT    0
#define ZEROED_THREAD 1
#define ZEROED_AUTO   2

// Align padding based on block offset
#ifdef HXCPP_ALIGN_ALLOC
    #define ALIGN_PADDING(x) (4-(x&4))
#else
    #define ALIGN_PADDING(x) 0
#endif

struct BlockDataInfo
{
   int             mId;
   int             mGroupId;
   BlockData       *mPtr;

   unsigned int allocStart[IMMIX_LINES];

   HoleRange    mRanges[MAX_HOLES];
   int          mHoles;

   int          mUsedRows;
   int          mMaxHoleSize;
   int          mMoveScore;
   int          mUsedBytes;
   int          mFraggedRows;
   bool         mPinned;
   unsigned char mZeroed;
   bool         mReclaimed;
   bool         mOwned;
   #ifdef HXCPP_GC_GENERATIONAL
   bool         mHasSurvivor;
   #endif
   #ifdef HXCPP_GC_CONCURRENT
   // Epoch at which this block was last claimed by an allocator
   int          mConcurrentOwnEpoch;
   // A scrubbing sweep had to skip this block: scrub it in the next sweep
   //  that finds it quiesced, without waiting for the next scrubbing cycle
   bool         mConcurrentScrubPending;
   #endif
   volatile int mZeroLock;


   BlockDataInfo(int inGid, BlockData *inData)
   {
      if (gBlockInfoEmptySlots)
      {
         for(int i=0;i<gBlockInfo->size();i++)
            if ( !(*gBlockInfo)[i] )
            {
               gBlockInfoEmptySlots--;
               mId = i;
               (*gBlockInfo)[i] = this;
               break;
            }
      }
      else
      {
         if (gBlockInfo==0)
            gBlockInfo = new hx::QuickVec<BlockDataInfo *>;
         mId = gBlockInfo->size();
         gBlockInfo->push( this );
      }


      mZeroLock = 0;
      mOwned = false;
      #ifdef HXCPP_GC_CONCURRENT
      mConcurrentOwnEpoch = 0;
      mConcurrentScrubPending = false;
      #endif
      mGroupId = inGid;
      mPtr     = inData;
      inData->mId = mId;
      #ifdef SHOW_MEM_EVENTS
      //GCLOG("  create block %d : %p -> %p\n",  mId, this, mPtr );
      #endif
      clear();
   }

   void clear()
   {
      mUsedRows = 0;
      mUsedBytes = 0;
      mFraggedRows = 0;
      mPinned = false;
      ZERO_MEM(allocStart,sizeof(int)*IMMIX_LINES);
      ZERO_MEM(mPtr->mRowMarked+IMMIX_HEADER_LINES, IMMIX_USEFUL_LINES); 
      mRanges[0].start = IMMIX_HEADER_LINES << IMMIX_LINE_BITS;
      mRanges[0].length = IMMIX_USEFUL_LINES << IMMIX_LINE_BITS;
      mMaxHoleSize = mRanges[0].length;
      mMoveScore = 0;
      mHoles = 1;
      mZeroed = ZEROED_NOT;
      mReclaimed = true;
      mZeroLock = 0;
      mOwned = false;
   }

   void makeFull()
   {
      mUsedRows = IMMIX_USEFUL_LINES;
      mUsedBytes = mUsedRows<<IMMIX_LINE_BITS;
      mFraggedRows = 0;
      memset(mPtr->mRowMarked+IMMIX_HEADER_LINES, 1,IMMIX_USEFUL_LINES); 
      mRanges[0].start = 0;
      mRanges[0].length = 0;
      mMaxHoleSize = 0;
      mMoveScore = 0;
      mHoles = 0;
      mZeroed = ZEROED_AUTO;
      mReclaimed = true;
      mZeroLock = 0;
      mOwned = false;
   }


   void clearBlockMarks()
   {
      mPinned = false;
      #ifdef HXCPP_GC_GENERATIONAL
      mHasSurvivor = false;
      #endif
   }

   void clearRowMarks()
   {
      clearBlockMarks();
      ZERO_MEM((char *)mPtr+IMMIX_HEADER_LINES, IMMIX_USEFUL_LINES);
   }

   inline int GetFreeRows() const { return (IMMIX_USEFUL_LINES - mUsedRows); }
   inline int GetFreeData() const { return (IMMIX_USEFUL_LINES - mUsedRows)<<IMMIX_LINE_BITS; }


   bool zeroAndUnlock()
   {
      bool doZero = !mZeroed;
      if (doZero)
      {
         if (!mReclaimed)
            reclaim<false>(0);

         for(int i=0;i<mHoles;i++)
             ZERO_MEM( (char *)mPtr+mRanges[i].start, mRanges[i].length );
         mZeroed = ZEROED_THREAD;

         #ifdef HXCPP_GC_CONCURRENT
         // The concurrent marker may racily follow freshly stored pointers
         //  into this block.  Make sure it can never observe pre-zero
         //  garbage at a new allocation site.
         if (hx::gConcurrentGcMarkActive)
            std::atomic_thread_fence(std::memory_order_release);
         #endif
      }
      // The zeroed holes and the block state must be visible to the next owner, which may
      //  run on another core
      std::atomic_thread_fence(std::memory_order_release);
      mZeroLock = 0;
      return doZero;
   }

   bool tryZero()
   {
      if (mZeroed)
         return false;

      if (_hx_atomic_compare_exchange(&mZeroLock, 0,1) == 0)
         return zeroAndUnlock();

      return false;
   }

   void destroy()
   {
      #ifdef SHOW_MEM_EVENTS_VERBOSE
      GCLOG("  release block %d : %p\n",  mId, this );
      #endif
      (*gBlockInfo)[mId] = 0;
      gBlockInfoEmptySlots++;
      delete this;
   }

   bool isEmpty() const { return mUsedRows == 0; }
   int getUsedRows() const { return mUsedRows; }

   void getStats(BlockDataStats &outStats)
   {
      outStats.rowsInUse += mUsedRows;
      outStats.bytesInUse += mUsedBytes;
      outStats.fraggedRows += mFraggedRows;
      //outStats.bytesInUse += 0;
      outStats.fragScore += mPinned ? (mMoveScore>0?1:0) : mMoveScore;

      if (mUsedRows==0)
         outStats.emptyBlocks++;
      if (mMoveScore> FRAG_THRESH )
         outStats.fraggedBlocks++;
   }

   #ifdef HX_GC_VERIFY_ALLOC_START
   void verifyAllocStart()
   {
      unsigned char *rowMarked = mPtr->mRowMarked;

      for(int r = IMMIX_HEADER_LINES; r<IMMIX_LINES; r++)
      {
         if (!rowMarked[r] && allocStart[r])
         {
            printf("allocStart set without marking\n");
            DebuggerTrap();
         }
      }
   }
   #endif

   #ifdef HXCPP_GC_CONCURRENT
   inline void concurrentSwapShadowRows()
   {
      memcpy( mPtr->mRowMarked + IMMIX_HEADER_LINES,
              sgConcurrentShadowRows + (size_t)mId*IMMIX_LINES + IMMIX_HEADER_LINES,
              IMMIX_USEFUL_LINES );
   }
   #endif

   void countRows(BlockDataStats &outStats)
   {
      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentSwapShadow)
         concurrentSwapShadowRows();
      #endif

      unsigned char *rowMarked = mPtr->mRowMarked;
      unsigned int *rowTotals = ((unsigned int *)rowMarked) + 1;

      // TODO - sse/neon
      #ifdef HXCPP_GC_BIG_BLOCKS
      unsigned int total = 0;
      #else
      unsigned int total = rowMarked[2] + rowMarked[3];
      #endif

      total +=
       rowTotals[0]  + rowTotals[1]  + rowTotals[2]  + rowTotals[3]  + rowTotals[4] +
       rowTotals[5]  + rowTotals[6]  + rowTotals[7]  + rowTotals[8]  + rowTotals[9] +
       rowTotals[10] + rowTotals[11] + rowTotals[12] + rowTotals[13] + rowTotals[14] +
       rowTotals[15] + rowTotals[16] + rowTotals[17] + rowTotals[18] + rowTotals[19] +
       rowTotals[20] + rowTotals[21] + rowTotals[22] + rowTotals[23] + rowTotals[24] +
       rowTotals[25] + rowTotals[26] + rowTotals[27] + rowTotals[28] + rowTotals[29] +
       rowTotals[30] + rowTotals[31] + rowTotals[32] + rowTotals[33] + rowTotals[34] +
       rowTotals[35] + rowTotals[36] + rowTotals[37] + rowTotals[38] + rowTotals[39] +
       rowTotals[40] + rowTotals[41] + rowTotals[42] + rowTotals[43] + rowTotals[44] +
       rowTotals[45] + rowTotals[46] + rowTotals[47] + rowTotals[48] + rowTotals[49] +
       rowTotals[50] + rowTotals[51] + rowTotals[52] + rowTotals[53] + rowTotals[54] +
       rowTotals[55] + rowTotals[56] + rowTotals[57] + rowTotals[58] + rowTotals[59] +
       rowTotals[60] + rowTotals[61] + rowTotals[62];


      #ifdef HXCPP_GC_BIG_BLOCKS
      rowTotals += 63;
      total +=
       rowTotals[0]  + rowTotals[1]  + rowTotals[2]  + rowTotals[3]  + rowTotals[4] +
       rowTotals[5]  + rowTotals[6]  + rowTotals[7]  + rowTotals[8]  + rowTotals[9] +
       rowTotals[10] + rowTotals[11] + rowTotals[12] + rowTotals[13] + rowTotals[14] +
       rowTotals[15] + rowTotals[16] + rowTotals[17] + rowTotals[18] + rowTotals[19] +
       rowTotals[20] + rowTotals[21] + rowTotals[22] + rowTotals[23] + rowTotals[24] +
       rowTotals[25] + rowTotals[26] + rowTotals[27] + rowTotals[28] + rowTotals[29] +
       rowTotals[30] + rowTotals[31] + rowTotals[32] + rowTotals[33] + rowTotals[34] +
       rowTotals[35] + rowTotals[36] + rowTotals[37] + rowTotals[38] + rowTotals[39] +
       rowTotals[40] + rowTotals[41] + rowTotals[42] + rowTotals[43] + rowTotals[44] +
       rowTotals[45] + rowTotals[46] + rowTotals[47] + rowTotals[48] + rowTotals[49] +
       rowTotals[50] + rowTotals[51] + rowTotals[52] + rowTotals[53] + rowTotals[54] +
       rowTotals[55] + rowTotals[56] + rowTotals[57] + rowTotals[58] + rowTotals[59] +
       rowTotals[60] + rowTotals[61] + rowTotals[62] + rowTotals[63];

      #endif

      mUsedRows = (total & 0xff) + ((total>>8) & 0xff) + ((total>>16)&0xff) + ((total>>24)&0xff);
      mUsedBytes = mUsedRows<<IMMIX_LINE_BITS;

      outStats.rowsInUse += mUsedRows;
      outStats.bytesInUse += mUsedBytes;
      outStats.fraggedRows += mFraggedRows;
      mFraggedRows = 0;
      mHoles = 0;

      if (mUsedRows==IMMIX_USEFUL_LINES)
      {
         // All rows used - write the block off
         mMoveScore = 0;
         mZeroed = ZEROED_AUTO;
         mReclaimed = true;
      }
      else
      {
         mZeroed = ZEROED_NOT;
         mReclaimed = false;
      }

      int left = (IMMIX_USEFUL_LINES - mUsedRows) << IMMIX_LINE_BITS;
      #ifdef HXCPP_GC_CONCURRENT
      // Optimistic upper bound - reclaim() recomputes the true hole size
      //  before the block is used.  Without this the cached value decays
      //  monotonically between (rare) full reclaims and the free list
      //  starves, thrashing minor collects.
      mMaxHoleSize = left;
      #else
      if (left<mMaxHoleSize)
         mMaxHoleSize = left;
      #endif

      // Released last: the concurrent sweep calls this with the mutators running, and an
      //  allocator may claim the block as soon as it reads it unowned and unlocked. It must
      //  then see the final state (zeroed, reclaimed, holes), not a stale one.
      std::atomic_thread_fence(std::memory_order_release);
      mOwned = false;
      mZeroLock = 0;
   }

   template<bool FULL>
   void reclaim(BlockDataStats *outStats)
   {
      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentSwapShadow)
         concurrentSwapShadowRows();
      #endif

      HoleRange *ranges = mRanges;
      ranges[0].length = 0;
      mZeroed = ZEROED_NOT;
      int usedBytes = 0;

      unsigned char *rowMarked = mPtr->mRowMarked;

      int r = IMMIX_HEADER_LINES;
      // Count unused rows ....
     
      // start on 4-byte boundary...
      #ifdef HXCPP_ALIGN_ALLOC
      while(r<4 && rowMarked[r]==0)
         r++;
      if (!rowMarked[r])
      #endif
      {
         while(r<(IMMIX_LINES-4) && *(int *)(rowMarked+r)==0 )
            r += 4;
         while(r<(IMMIX_LINES) && rowMarked[r]==0)
            r++;
      }

      if (r==IMMIX_LINES)
      {
         ranges[0].start  = IMMIX_HEADER_LINES<<IMMIX_LINE_BITS;
         ranges[0].length = (IMMIX_USEFUL_LINES)<<IMMIX_LINE_BITS;
         mMaxHoleSize = (IMMIX_USEFUL_LINES)<<IMMIX_LINE_BITS;
         mUsedRows = 0;
         mHoles = 1;
         mMoveScore = 0;
         ZERO_MEM(allocStart+IMMIX_HEADER_LINES, IMMIX_USEFUL_LINES*sizeof(int));
      }
      else
      {
         int hole = 0;

         if (r>IMMIX_HEADER_LINES)
         {
            ranges[hole].start  = IMMIX_HEADER_LINES;
            ranges[hole].length = r-IMMIX_HEADER_LINES;
            hole++;
         }

         while(r<IMMIX_LINES)
         {
            if (rowMarked[r])
            {
               if (FULL)
               {
                  unsigned int &starts = allocStart[r];
                  if (starts)
                  {
                     unsigned int *headerPtr = ((unsigned int *)mPtr->mRow[r]);
                     #define CHECK_FLAG(i,byteMask) \
                     { \
                        unsigned int mask = 1<<i; \
                        if ( starts & mask ) \
                        { \
                           unsigned int header = headerPtr[i]; \
                           if ( (header & IMMIX_ALLOC_MARK_ID) != hx::gMarkID ) \
                           { \
                              starts ^= mask; \
                              if (!(starts & byteMask)) \
                                 break; \
                           } \
                           else \
                              usedBytes += sizeof(int) + ((header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT); \
                        } \
                     }

                     if (starts & 0x000000ff)
                        for(int i=0;i<8;i++)
                           CHECK_FLAG(i,0x000000ff);

                     if (starts & 0x0000ff00)
                        for(int i=8;i<16;i++)
                           CHECK_FLAG(i,0x0000ff00);

                     if (starts & 0x00ff0000)
                        for(int i=16;i<24;i++)
                           CHECK_FLAG(i,0x00ff0000);

                     if (starts & 0xff000000)
                        for(int i=24;i<32;i++)
                           CHECK_FLAG(i,0xff000000);
                  }
               }
               r++;
            }
            else
            {
               int start = r;
               ranges[hole].start = start;

               #ifdef HXCPP_ALIGN_ALLOC
               int alignR = (r+3) & ~3;
               while(r<alignR && rowMarked[r]==0)
                  r++;
               if (!rowMarked[r])
               #endif
               {
                  while(r<(IMMIX_LINES-4) && *(int *)(rowMarked+r)==0 )
                     r += 4;
                  while(r<(IMMIX_LINES) && rowMarked[r]==0)
                     r++;
               }
               ranges[hole].length = r-start;
               hole++;
            }
         }


         int freeLines = 0;
         // Convert hole rows to hole bytes...
         mMaxHoleSize = 0;
         for(int h=0;h<hole;h++)
         {
            int s = ranges->start;
            int l = ranges->length;
            freeLines += l;
            ZERO_MEM(allocStart+s, l*sizeof(int));

            int sBytes = s<<IMMIX_LINE_BITS;
            ranges->start = sBytes;

            int lBytes = l<<IMMIX_LINE_BITS;
            ranges->length = lBytes;

            if (lBytes>mMaxHoleSize)
              mMaxHoleSize = lBytes;

            ranges++;
         }
         mUsedRows = IMMIX_USEFUL_LINES - freeLines;
         mHoles = hole;
      }

      mUsedBytes =  FULL ? usedBytes : (mUsedRows<<IMMIX_LINE_BITS);
      mMoveScore = calcFragScore();
      mReclaimed = true;

      if (outStats)
      {
         outStats->rowsInUse += mUsedRows;
         outStats->bytesInUse += mUsedBytes;
         outStats->fragScore += mMoveScore;
         outStats->fraggedRows += mFraggedRows;

         if (mUsedRows==0)
            outStats->emptyBlocks++;
         if (mMoveScore> FRAG_THRESH )
            outStats->fraggedBlocks++;
      }

      mFraggedRows = 0;
   }

   int calcFragScore()
   {
      return mPinned ? 0 : (mHoles>3 ? mHoles-3 : 0) + 8 * (mUsedRows<<IMMIX_LINE_BITS) / (mUsedBytes+IMMIX_LINE_LEN);
   }


   // When known to be an actual object start...
   AllocType GetAllocTypeChecked(int inOffset, bool allowPrevious)
   {
      char time = mPtr->mRow[0][inOffset+HX_ENDIAN_MARK_ID_BYTE_HEADER];
      if ( ((time+1) & MARK_BYTE_MASK) != (gByteMarkID & MARK_BYTE_MASK)  )
      {
         // Object is either out-of-date, or already marked....
         return time==gByteMarkID ? allocMarked : allocNone;
      }

      if (!allowPrevious)
         return allocNone;

      if (*(unsigned int *)(mPtr->mRow[0] + inOffset) & IMMIX_ALLOC_IS_CONTAINER)
      {
         // See if object::new has been called, but not constructed yet ...
         void **vtable = (void **)(mPtr->mRow[0] + inOffset + sizeof(int));
         if (vtable[0]==0)
         {
            // GCLOG("Partially constructed object.");
            return allocString;
         }
         return allocObject;
      }

      return allocString;
   }

   #ifdef HXCPP_GC_NURSERY
   AllocType GetEnclosingNurseryType(int inOffset, void **outPtr)
   {
      // The block did not get used in the previous cycle, so allocStart is invalid and
      //  no new objects should be in here
      if (!mZeroed)
         return allocNone;
      // For the nursery(generational) case, the allocStart markers are not set
      // So trace tne new object links through the new allocation holes
      for(int h=0;h<mHoles;h++)
      {
         int scan = mRanges[h].start;
         if (inOffset<scan)
            break;

         int size = 0;
         int last = scan + mRanges[h].length;
         if (inOffset<last)
         {
            #ifdef HXCPP_ALIGN_ALLOC
            // Make sure header scan is odd-int aligned so the following object will be even-int
            // aligned
            if (!(scan & 0x4))
               scan += 4;
            #endif

            // Found hole that the object was possibly allocated in
            while(scan<=inOffset)
            {
               // Trace along the hole...
               unsigned int header = *(unsigned int *)(mPtr->mRow[0]+scan);
               if (!(header & 0xff000000))
                  size = header & 0x0000ffff;
               else
                  size = (header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT;

               int end = scan+size+sizeof(int);
               if (!size || end > last)
                  return allocNone;

               if (inOffset>=scan && inOffset<end)
               {
                  if (inOffset>scan+sgCheckInternalOffset)
                     return allocNone;

                  *outPtr = mPtr->mRow[0] + scan + sizeof(int);

                  if (header & IMMIX_ALLOC_IS_CONTAINER)
                  {
                     // See if object::new has been called, but not constructed yet ...
                     void **vtable = (void **)(mPtr->mRow[0] + scan + sizeof(int));
                     if (vtable[0]==0)
                     {
                        // GCLOG("Partially constructed object.");
                        return allocString;
                     }
                     return allocObject;
                  }
                  return allocString;
               }
               scan = end;
               #ifdef HXCPP_ALIGN_ALLOC
               // Make sure scan is odd-int aligned so the following object will be even-int
               // aligned
               if (!(scan & 0x4))
                  scan += 4;
               #endif
            }
            break;
         }
      }
      return allocNone;
}
   #endif

   #ifdef HXCPP_GC_NURSERY
   // True when GetAllocType would have to walk the nursery holes
   inline bool IsNurseryCandidate(int inOffset)
   {
      int r = inOffset >> IMMIX_LINE_BITS;
      if (r < IMMIX_HEADER_LINES || r >= IMMIX_LINES)
         return false;
      return !( allocStart[r] & hx::gImmixStartFlag[inOffset &127]) && mZeroed;
   }

   // GetEnclosingNurseryType for many offsets of this block at once, sorted
   //  ascending: one walk along each hole instead of one walk from the hole
   //  start per pointer. Gives the same answers (the walk visits the same
   //  headers in the same order). outTypes[i] is the type of inOffsets[i].
   void GetEnclosingNurseryTypes(const int *inOffsets, int inCount, AllocType *outTypes)
   {
      int h = 0;
      // Walk state in hole h: next header position, -1 before the walk of
      //  the hole starts, -2 when the rest of the hole cannot be walked
      //  (zero or oversized header)
      int scan = -1;
      int last = 0;
      int i = 0;
      while(i<inCount)
      {
         int offset = inOffsets[i];
         // Move to the hole that may hold this offset
         while(h<mHoles && offset >= mRanges[h].start + mRanges[h].length)
         {
            h++;
            scan = -1;
         }
         if (h>=mHoles || offset<mRanges[h].start)
         {
            outTypes[i++] = allocNone;
            continue;
         }
         if (scan==-1)
         {
            scan = mRanges[h].start;
            last = scan + mRanges[h].length;
            #ifdef HXCPP_ALIGN_ALLOC
            if (!(scan & 0x4))
               scan += 4;
            #endif
         }
         if (scan==-2)
         {
            outTypes[i++] = allocNone;
            continue;
         }

         AllocType result = allocNone;
         while(scan<=offset)
         {
            unsigned int header = *(unsigned int *)(mPtr->mRow[0]+scan);
            int size;
            if (!(header & 0xff000000))
               size = header & 0x0000ffff;
            else
               size = (header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT;

            int end = scan+size+sizeof(int);
            if (!size || end > last)
            {
               // The rest of this hole is not walkable
               scan = -2;
               break;
            }

            if (offset>=scan && offset<end)
            {
               // Stay on this object: the next offset may point into it too
               if (offset>scan+sgCheckInternalOffset)
                  break;

               if (header & IMMIX_ALLOC_IS_CONTAINER)
               {
                  void **vtable = (void **)(mPtr->mRow[0] + scan + sizeof(int));
                  result = vtable[0]==0 ? allocString : allocObject;
               }
               else
                  result = allocString;
               break;
            }
            scan = end;
            #ifdef HXCPP_ALIGN_ALLOC
            if (!(scan & 0x4))
               scan += 4;
            #endif
         }
         outTypes[i++] = result;
      }
   }
   #endif

   AllocType GetAllocType(int inOffset,bool inAllowPrevious)
   {
      // Row that the header would be on
      int r = inOffset >> IMMIX_LINE_BITS;

      // Out of bounds - can't be a new object start
      if (r < IMMIX_HEADER_LINES || r >= IMMIX_LINES)
      {
         return allocNone;
      }

      // Does a live object start on this row
      if ( !( allocStart[r] & hx::gImmixStartFlag[inOffset &127]) )
      {
         #ifdef HXCPP_GC_NURSERY
         void *ptr;
         return GetEnclosingNurseryType(inOffset,&ptr);
         #endif
         //Not a actual start...
         return allocNone;
      }

      return GetAllocTypeChecked(inOffset,inAllowPrevious);
   }

   AllocType GetEnclosingAllocType(int inOffset,void **outPtr,bool inAllowPrevious)
   {
      for(int dx=0;dx<=sgCheckInternalOffset;dx+=4)
      {
         int blockOffset = inOffset - dx;
         if (blockOffset >= 0)
         {
            int r = blockOffset >> IMMIX_LINE_BITS;
            if (r >= IMMIX_HEADER_LINES && r < IMMIX_LINES)
            {
               // Normal, good alloc
               int rowPos = hx::gImmixStartFlag[blockOffset &127];
               if ( allocStart[r] & rowPos )
               {
                  // Found last valid object - is it big enough?
                  unsigned int header =  *(unsigned int *)((char *)mPtr + blockOffset);
                  int size = (header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT;
                  // Valid object not big enough...
                  if (blockOffset + size +sizeof(int) <= inOffset )
                     break;

                  // If the object is old, it could be the tail end of an old row that
                  //  thinks is is covering this row, but it is not because this row is reused.
                  // So we can say there is no other object that could be covering
                  //  this spot, but not that it is not a nursery object.
                  AllocType result = GetAllocTypeChecked(blockOffset,inAllowPrevious);
                  if (result!=allocNone)
                  {
                     *outPtr = (void *)(mPtr->mRow[0] + blockOffset + sizeof(int));
                     return result;
                  }
                  break;
               }
            }
          }
      }

      #ifdef HXCPP_GC_NURSERY
      return GetEnclosingNurseryType(inOffset,outPtr);
      #endif
      // Not a actual start...
      return allocNone;
   }


   void pin() { mPinned = true; }


   #ifdef HXCPP_VISIT_ALLOCS
   void VisitBlock(hx::VisitContext *inCtx)
   {
      if (isEmpty())
         return;

      unsigned char *rowMarked = mPtr->mRowMarked;
      for(int r=IMMIX_HEADER_LINES;r<IMMIX_LINES;r++)
      {
         if (rowMarked[r])
         {
            unsigned int starts = allocStart[r];
            if (!starts)
               continue;
            unsigned char *row = mPtr->mRow[r];
            for(int i=0;i<32;i++)
            {
               int pos = i<<2;
               if ( (starts & (1<<i)) &&
                   (row[pos+HX_ENDIAN_MARK_ID_BYTE_HEADER]&FULL_MARK_BYTE_MASK) == gByteMarkID)
                  {
                     if ( (*(unsigned int *)(row+pos)) & IMMIX_ALLOC_IS_CONTAINER )
                     {
                        hx::Object *obj = (hx::Object *)(row+pos+4);
                        // May be partially constructed
                        if (*(void **)obj)
                           obj->__Visit(inCtx);
                     }
                  }
            }
         }
      }
   }
   #endif

   #ifdef HXCPP_GC_VERIFY
   void verify(const char *inWhere)
   {
      for(int i=IMMIX_HEADER_LINES;i<IMMIX_LINES;i++)
      {
         for(int j=0;j<32;j++)
            if (allocStart[i] & (1<<j))
            {
               unsigned int header = *(unsigned int *)( (char *)mPtr + i*IMMIX_LINE_LEN + j*4 );
               if ((header & IMMIX_ALLOC_MARK_ID) == hx::gMarkID )
               {
                  int rows = header & IMMIX_ALLOC_ROW_COUNT;
                  if (rows==0)
                  {
                     printf("BAD ROW0 %s\n", inWhere);
                     DebuggerTrap();
                  }
                  for(int r=0;r<rows;r++)
                     if (!mPtr->mRowMarked[r+i])
                     {
                        printf("Unmarked row %dx %d/%d %s, t=%d!\n", i, r, rows, inWhere,sgTimeToNextTableUpdate);
                        DebuggerTrap();
                     }
               }
            }
         }

   }
   #endif
};





bool MostUsedFirst(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->getUsedRows() > inB->getUsedRows();
}

bool BiggestFreeFirst(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->mMaxHoleSize > inB->mMaxHoleSize;
}
bool SmallestFreeFirst(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->mMaxHoleSize < inB->mMaxHoleSize;
}


bool LeastUsedFirst(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->getUsedRows() < inB->getUsedRows();
}



bool SortMoveOrder(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->mMoveScore > inB->mMoveScore;
}


namespace hx
{



void BadImmixAlloc()
{

   #ifdef HX_WINRT
   WINRT_LOG("Bad local allocator - requesting memory from unregistered thread!");
   #else
   #ifdef ANDROID
   __android_log_print(ANDROID_LOG_ERROR, "hxcpp",
   #else
   fprintf(stderr,
   #endif

   "Bad local allocator - requesting memory from unregistered thread!"

   #ifdef ANDROID
   );
   #else
   );
   #endif
   #endif

   DebuggerTrap();
}



void GCCheckPointer(void *inPtr)
{
   #ifdef HXCPP_GC_DEBUG_ALWAYS_MOVE
   if (hx::sgPointerMoved.find(inPtr)!=hx::sgPointerMoved.end())
   {
      GCLOG("Accessing moved pointer %p\n", inPtr);
      DebuggerTrap();
   }
   #endif

   unsigned char&mark = ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE];
   #ifdef HXCPP_GC_NURSERY
   if (mark)
   #endif
   if ( !(mark & HX_GC_CONST_ALLOC_MARK_BIT) && (mark&FULL_MARK_BYTE_MASK)!=gByteMarkID  )
   {
      GCLOG("Old object access %p\n", inPtr);
      NullReference("Object", false);
   }
}


void GCOnNewPointer(void *inPtr)
{
   #ifdef HXCPP_ALIGN_ALLOC
   if ( (size_t)inPtr & 0x7 )
   {
      GCLOG("Misaligned pointer %p\n", inPtr);
      NullReference("Object", false);
   }
   #endif

   #ifdef HXCPP_GC_DEBUG_ALWAYS_MOVE
   hx::sgPointerMoved.erase(inPtr);
   _hx_atomic_add(&sgAllocsSinceLastSpam, 1);
   #endif
}

// --- Marking ------------------------------------

struct MarkInfo
{
   const char *mClass;
   const char *mMember;
};

struct GlobalChunks
{
   volatile MarkChunk *processList;
   volatile int       processListPopLock;
   volatile MarkChunk *freeList;
   volatile int       freeListPopLock;

   GlobalChunks()
   {
      processList = 0;
      freeList = 0;
      freeListPopLock = 0;
      processListPopLock = 0;
   }

   MarkChunk *pushJobNoWake(MarkChunk *inChunk)
   {
      while(true)
      {
         MarkChunk *head = (MarkChunk *)processList;
         inChunk->next = head;
         if (_hx_atomic_compare_exchange_cast_ptr(&processList, head, inChunk) == head)
            break;
      }

      return alloc();
   }

   MarkChunk *pushJob(MarkChunk *inChunk,bool inAndAlloc)
   {
      while(true)
      {
         MarkChunk *head = (MarkChunk *)processList;
         inChunk->next = head;
         if (_hx_atomic_compare_exchange_cast_ptr(&processList, head, inChunk) == head)
            break;
      }

      #ifdef PROFILE_THREAD_USAGE
      _hx_atomic_add(&sThreadChunkPushCount, 1);
      #endif

      if (MAX_GC_THREADS>1 && sLazyThreads)
      {
         std::lock_guard<std::mutex> l(sThreadPoolLock);

         #ifdef PROFILE_THREAD_USAGE
           #define CHECK_THREAD_WAKE(tid) \
            if (MAX_GC_THREADS >tid && sgThreadCount>tid && (!(sRunningThreads & (1<<tid)))) { \
            wakeThreadLocked(tid); \
            sThreadChunkWakes++; \
           } 
         #else
           #define CHECK_THREAD_WAKE(tid)  \
            if (MAX_GC_THREADS >tid && sgThreadCount>tid && (!(sRunningThreads & (1<<tid)))) { \
            wakeThreadLocked(tid); \
           }
         #endif


         CHECK_THREAD_WAKE(0)
         else CHECK_THREAD_WAKE(1)
         else CHECK_THREAD_WAKE(2)
         else CHECK_THREAD_WAKE(3)
         else CHECK_THREAD_WAKE(4)
         else CHECK_THREAD_WAKE(5)
         else CHECK_THREAD_WAKE(6)
         else CHECK_THREAD_WAKE(7)
      }

      if (inAndAlloc)
         return alloc();
      return 0;
   }

   void addLocked(MarkChunk *inChunk)
   {
      inChunk->next = (MarkChunk *)processList;
      processList = (volatile MarkChunk *)inChunk;
   }

   void copyPointers( QuickVec<hx::Object *> &outPointers,bool andFree=false)
   {
      int size = 0;
      for(MarkChunk *c =(MarkChunk *)processList; c; c=c->next )
         size += c->count;

      outPointers.setSize(size);
      int idx = 0;
      if (andFree)
      {
         while(processList)
         {
            MarkChunk *c = (MarkChunk *)processList;
            processList = c->next;

            for(int i=0;i<c->count;i++)
               outPointers[idx++] = c->stack[i];
            c->count = 0;
            c->next = (MarkChunk *)freeList;
            freeList = c;
         }
      }
      else
      {
         for(MarkChunk *c = (MarkChunk *)processList; c; c=c->next )
         {
            for(int i=0;i<c->count;i++)
               outPointers[idx++] = c->stack[i];
         }
      }
   }

   int takeArrayJob(hx::Object **inPtr, int inLen)
   {
      if (sLazyThreads)
      {
         int n = (inLen/2) & ~15;

         if (n)
         {
            MarkChunk *chunk = alloc();
            chunk->count = MarkChunk::OBJ_ARRAY_JOB;
            chunk->arrayBase = inPtr;
            chunk->arrayElements = n;

            pushJob(chunk,false);
         }

         // Return how many to skip
         return n;
      }

      return 0;
   }

   inline void release(MarkChunk *inChunk)
   {
      while(true)
      {
         MarkChunk *head = (MarkChunk *)freeList;
         inChunk->next = head;
         if (_hx_atomic_compare_exchange_cast_ptr(&freeList, head, inChunk) == head)
            return;
      }
   }


   MarkChunk *popJobLocked(MarkChunk *inChunk)
   {
      if (inChunk)
         release(inChunk);

      while(_hx_atomic_compare_exchange(&processListPopLock, 0, 1) != 0)
      {
         // Spin
         #ifdef PROFILE_THREAD_USAGE
         _hx_atomic_add(&sSpinCount, 1);
         #endif
      }

      while(true)
      {
         MarkChunk *head = (MarkChunk *)processList;
         if (!head)
         {
            processListPopLock = 0;
            return 0;
         }
         MarkChunk *next = head->next;
         if (_hx_atomic_compare_exchange_cast_ptr(&processList, head, next) == head)
         {
            processListPopLock = 0;

            head->next = 0;
            return head;
         }
      }
      return 0;
   }


   void completeThreadLocked(int inThreadId)
   {
      if (!(sRunningThreads & (1<<inThreadId)))
      {
         printf("Complete non-running thread?\n");
         DebuggerTrap();
      }
      sRunningThreads &= ~(1<<inThreadId);
      sLazyThreads = sRunningThreads != sAllThreads;

      if (!sRunningThreads)
         SignalThreadPool(sThreadJobDone,sThreadJobDoneSleeping);
   }


   // Optionally returns inChunk to empty pool (while we have the lock),
   //  and returns a new job if there is one
   MarkChunk *popJobOrFinish(MarkChunk *inChunk,int inThreadId)
   {
      #ifdef HX_MULTI_THREAD_MARKING
      if (sAllThreads)
      {
         MarkChunk *result =  popJobLocked(inChunk);
         if (!result)
         {
            for(int spinCount = 0; spinCount<10000; spinCount++)
            {
               if ( sgThreadPoolAbort || sAllThreads == (1<<inThreadId) )
                  break;
               if (processList)
               {
                  result =  popJobLocked(0);
                  if (result)
                     return result;
               }
            }
            std::lock_guard<std::mutex> l(sThreadPoolLock);
            completeThreadLocked(inThreadId);
         }
         return result;
      }
      #endif

      return popJobLocked(inChunk);
   }


   void free(MarkChunk *inChunk)
   {
      release(inChunk);
   }

   inline MarkChunk *alloc()
   {
      while(_hx_atomic_compare_exchange(&freeListPopLock, 0, 1) != 0)
      {
         // Spin
         #ifdef PROFILE_THREAD_USAGE
         _hx_atomic_add(&sSpinCount, 1);
         #endif
      }

      while(true)
      {
         MarkChunk *head = (MarkChunk *)freeList;
         if (!head)
         {
            freeListPopLock = 0;
            return new MarkChunk;
         }
         MarkChunk *next = head->next;
         if (_hx_atomic_compare_exchange_cast_ptr(&freeList, head, next) == head)
         {
            freeListPopLock = 0;

            head->next = 0;
            return head;
         }
      }
   }




   MarkChunk *getInitJob()
   {
      MarkChunk *result = popJobLocked(0);
      if (result)
      {
         if (result->count==MarkChunk::OBJ_ARRAY_JOB)
         {
            GCLOG("Popped array job?\n");
            pushJob(result,false);
         }
         else
            return result;
      }
      return alloc();
   }

};

HX_IMMORTAL_GLOBAL(GlobalChunks, sGlobalChunks);

#ifdef HXCPP_GC_CONCURRENT

static void ConcurrentGcPushDirtyChunk(MarkChunk *inChunk)
{
   while(true)
   {
      MarkChunk *head = (MarkChunk *)sgConcurrentDirtyList;
      inChunk->next = head;
      if (_hx_atomic_compare_exchange_cast_ptr(&sgConcurrentDirtyList, head, inChunk) == head)
         return;
   }
}

// Dijkstra-style barrier: called by the mutator when it stores a pointer to
//  an unmarked, non-const allocation while concurrent marking is running.
// Marking on the mutator side and handing the object to the markers through
//  the chunk lists (which use acquire/release CAS) means the markers always
//  observe fully initialised contents.
void ConcurrentGcShade(void *inValue, hx::StackContext *inCtx)
{
   unsigned int header = ((unsigned int *)inValue)[-1];
   if (header & HX_GC_CONST_ALLOC_BIT)
      return;

   if (!(header & 0xff000000))
   {
      // Zero mark byte: pre-cycle nursery alloc, or a stale view of an
      //  allocate-black object (which is already live - the byte write below
      //  then just re-writes the same value).
      // A zero size field means a large alloc, as in MarkAllocUnchecked: its
      //  header can still carry the IMMIX_HEADER_PRESERVE flags (a UTF-16 or
      //  hashed string), so testing the whole header is not enough. Such an
      //  alloc is not in an Immix block and must never reach the block lookup
      //  below (it read a block id from the memory around the string).
      if (!(header & 0xffff))
      {
         // Large nursery alloc (size lives at [-2]) or stale-black zeros
         ((unsigned char *)inValue)[HX_ENDIAN_MARK_ID_BYTE] = (unsigned char)gByteMarkID;
         return;
      }

      // Small pre-cycle nursery object: promote it the way the marker would
      size_t ptr_i = ((size_t)inValue)-sizeof(int);
      int size = header & 0xffff;
      int start = (int)(ptr_i & IMMIX_BLOCK_OFFSET_MASK);
      int startRow = start>>IMMIX_LINE_BITS;
      int blockId = *(BlockIdType *)(ptr_i & IMMIX_BLOCK_BASE_MASK);
      BlockDataInfo *info = (*gBlockInfo)[blockId];

      int endRow = (start + size + sizeof(int) + IMMIX_LINE_LEN-1)>>IMMIX_LINE_BITS;
      unsigned int newHeader = (header & IMMIX_HEADER_PRESERVE) |
                               (endRow -startRow) |
                               (size<<IMMIX_ALLOC_SIZE_SHIFT) |
                               gMarkID;
      *(unsigned int *)ptr_i = newHeader;

      volatile int *pos = (volatile int *)(info->allocStart + startRow);
      int val = *pos;
      while(_hx_atomic_compare_exchange(pos, val, val|(int)gImmixStartFlag[start&127]) != val)
         val = *pos;

      unsigned char *rowMark = ConcurrentShadowRow(ptr_i);
      for(int r=0;r<endRow-startRow;r++)
         rowMark[r] = 1;

      if (newHeader & IMMIX_ALLOC_IS_CONTAINER)
         inCtx->pushReferrer( (hx::Object *)inValue );
      return;
   }

   if ( (int)((header>>24) & FULL_MARK_BYTE_MASK) == (gByteMarkID & FULL_MARK_BYTE_MASK) )
      return;

   ((unsigned char *)inValue)[HX_ENDIAN_MARK_ID_BYTE] = (unsigned char)gByteMarkID;

   int rows = header & IMMIX_ALLOC_ROW_COUNT;
   if (rows)
   {
      unsigned char *rowMark = ConcurrentShadowRow( ((size_t)inValue) - sizeof(int) );
      for(int r=0;r<rows;r++)
         rowMark[r] = 1;
   }

   if (header & IMMIX_ALLOC_IS_CONTAINER)
      inCtx->pushReferrer( (hx::Object *)inValue );
}

// Queue inObj for a consistent re-scan during the remark pause.  Used when
//  pointers may have been copied into inObj without per-value barriers.
void ConcurrentGcDirtyObject(hx::Object *inObj, hx::StackContext *inCtx)
{
   volatile unsigned char *markPtr = ((volatile unsigned char *)inObj) + HX_ENDIAN_MARK_ID_BYTE;
   if (! *markPtr)
   {
      // Pre-cycle nursery object (or stale view of a black one) - promote it
      //  first so the remembered bit lands on a valid full header
      ConcurrentGcShade(inObj, inCtx);
   }
   unsigned char prev = ConcurrentAtomicOrByte(markPtr, HX_GC_REMEMBERED);
   if (prev & (HX_GC_REMEMBERED|HX_GC_CONST_ALLOC_MARK_BIT))
      return;

   MarkChunk *chunk = inCtx->mConcurrentDirty;
   if (!chunk)
      inCtx->mConcurrentDirty = chunk = sGlobalChunks.alloc();
   chunk->push(inObj);
   if (chunk->count==MarkChunk::SIZE)
   {
      ConcurrentGcPushDirtyChunk(chunk);
      inCtx->mConcurrentDirty = sGlobalChunks.alloc();
   }
}

// Allocate-black: write a fully marked header so objects created during the
//  cycle can never be swept, and the marker never needs to inspect them.
void ConcurrentGcAllocBlackHeader(hx::ImmixAllocator *inAlloc, unsigned char *inBuffer, int inSize, bool inContainer)
{
   int start = (int)(inBuffer - inAlloc->allocBase) - (int)sizeof(int);
   int startRow = start>>IMMIX_LINE_BITS;
   int endRow = (start + (int)sizeof(int) + inSize + IMMIX_LINE_LEN-1)>>IMMIX_LINE_BITS;

   ((unsigned int *)inBuffer)[-1] = (endRow-startRow) |
                                    (inSize<<IMMIX_ALLOC_SIZE_SHIFT) |
                                    (inContainer ? gMarkIDWithContainer : gMarkID);

   // Markers/shading may concurrently set start flags for pre-cycle nursery
   //  objects sharing these words - stay atomic
   volatile int *pos = (volatile int *)(inAlloc->allocStartFlags + startRow);
   int val = *pos;
   while(_hx_atomic_compare_exchange(pos, val, val|(int)gImmixStartFlag[start&127]) != val)
      val = *pos;

   unsigned char *rowMark = ConcurrentShadowRow( ((size_t)inBuffer) - sizeof(int) );
   int rows = endRow-startRow;
   for(int r=0;r<rows;r++)
      rowMark[r] = 1;
}

#endif // HXCPP_GC_CONCURRENT

class MarkContext
{
    #ifdef HXCPP_DEBUG
    MarkInfo  *mInfo;
    int       mPos;
    #endif

    int       mThreadId;
    MarkChunk *marking;


public:
    enum { StackSize = 8192 };

    bool isGenerational;

    MarkContext(int inThreadId = -1)
    {
       #ifdef HXCPP_DEBUG
       mInfo = new MarkInfo[StackSize];
       mPos = 0;
       #endif
       mThreadId = inThreadId;
       marking = sGlobalChunks.alloc();

       isGenerational = false;
    }
    ~MarkContext()
    {
       if (marking) sGlobalChunks.free(marking);
       #ifdef HXCPP_DEBUG
       delete [] mInfo;
       #endif
       // TODO: Free slabs
    }


    #ifdef HXCPP_DEBUG
    void PushClass(const char *inClass)
    {
       if (mPos<StackSize-1)
       {
          mInfo[mPos].mClass = inClass;
          mInfo[mPos].mMember = 0;
       }
       mPos++;
    }


    void SetMember(const char *inMember)
    {
       // Should not happen...
       if (mPos==0)
          return;
       if (mPos<StackSize)
          mInfo[mPos-1].mMember = inMember ? inMember : "Unknown";
    }
    void PopClass() { mPos--; }

    void Trace()
    {
       int n = mPos < StackSize ? mPos : StackSize;
       #ifdef ANDROID
       __android_log_print(ANDROID_LOG_ERROR, "trace", "Class referenced from");
       #else
       printf("Class referenced from:\n");
       #endif

       for(int i=0;i<n;i++)
          #ifdef ANDROID
          __android_log_print(ANDROID_LOG_INFO, "trace", "%s.%s",  mInfo[i].mClass, mInfo[i].mMember );
          #else
          printf("%s.%s\n",  mInfo[i].mClass, mInfo[i].mMember );
          #endif

       if (mPos>=StackSize)
       {
          #ifdef ANDROID
          __android_log_print(ANDROID_LOG_INFO, "trace", "... + deeper");
          #else
          printf("... + deeper\n");
          #endif
       }
    }
    #endif


    void pushObj(hx::Object *inObject)
    {
       if (marking->count < MarkChunk::SIZE)
       {
          marking->push(inObject);
       }
       else
       {
          marking = sGlobalChunks.pushJob(marking,true);
          marking->push(inObject);
       }
    }

    void init()
    {
       if (!marking)
          marking = sGlobalChunks.getInitJob();
    }

    void releaseJobs()
    {
       if (marking && marking->count)
       {
          sGlobalChunks.pushJob(marking,false);
       }
       else if (marking)
       {
          sGlobalChunks.release(marking);
       }
       marking = 0;
    }

    // Budget-aware variant of processMarkStack, used by the remark pause
    // inline drain: returns true when the queue was fully drained, false
    // when the deadline passed with work remaining. The chunk being
    // processed is handed back to the shared queue, so nothing is lost and
    // the remark can resume the world and retry concurrently.
    // (Runs single-threaded on the coordinator, no pool bookkeeping needed.)
    bool processMarkStackBudgeted(double inDeadline)
    {
       int sinceCheck = 0;
       while(true)
       {
          if (!marking || !marking->count)
          {
             marking = sGlobalChunks.popJobOrFinish(marking,mThreadId);
             if (!marking)
                return true;

             if (__hxcpp_time_stamp() > inDeadline)
             {
                // Deadline passed before starting the next job: hand it back
                sGlobalChunks.pushJob(marking,false);
                marking = 0;
                return false;
             }

             if (marking->count==MarkChunk::OBJ_ARRAY_JOB)
             {
                int n = marking->arrayElements;
                hx::Object **elems = marking->arrayBase;
                marking->count = 0;
                MarkObjectArray(elems, n, this);
                continue;
             }
          }

          while(marking)
          {
             if (++sinceCheck >= 64)
             {
                sinceCheck = 0;
                if (__hxcpp_time_stamp() > inDeadline)
                {
                   if (marking->count)
                   {
                      sGlobalChunks.pushJob(marking,false);
                      marking = 0;
                   }
                   return false;
                }
             }
             hx::Object *obj = marking->pop();
             if (obj)
                obj->__Mark(this);
             else
                break;
          }
       }
    }

    // The collecting thread helps the pool mark instead of sleeping until the
    //  workers are done: it drains the shared queue while the workers wake
    //  up and whenever chunks are queued. It is not part of the pool
    //  completion protocol (sRunningThreads): it returns as soon as the queue
    //  is empty, and the caller then joins the pool and drains any leftover.
    void processMarkStackHelper()
    {
       while(true)
       {
          if (!marking || !marking->count)
          {
             marking = sGlobalChunks.popJobLocked(marking);
             if (!marking)
                return;

             if (marking->count==MarkChunk::OBJ_ARRAY_JOB)
             {
                int n = marking->arrayElements;
                hx::Object **elems = marking->arrayBase;
                marking->count = 0;
                MarkObjectArray(elems, n, this);
                continue;
             }
          }

          while(marking)
          {
             hx::Object *obj = marking->pop();
             if (obj)
             {
                obj->__Mark(this);
                #ifdef HX_MULTI_THREAD_MARKING
                // Load balance
                if (sLazyThreads && marking->count>32)
                {
                   MarkChunk *c = sGlobalChunks.alloc();
                   marking->count -= 16;
                   c->count = 16;
                   memcpy( c->stack, marking->stack + marking->count, 16*sizeof(hx::Object *));
                   sGlobalChunks.pushJob(c,false);
                }
                #endif
             }
             else
                break;
          }
       }
    }

    void processMarkStack()
    {
       while(true)
       {
          if (!marking || !marking->count)
          {
             #ifdef HX_MULTI_THREAD_MARKING
             if (sgThreadPoolAbort)
             {
                releaseJobs();
                // Mark this pool thread as finished, or StopThreadJobs will
                //  wait forever while the wake-predicate keeps re-waking us
                if (mThreadId>=0 && sAllThreads)
                {
                   std::lock_guard<std::mutex> l(sThreadPoolLock);
                   if (sRunningThreads & (1<<mThreadId))
                      sGlobalChunks.completeThreadLocked(mThreadId);
                }
                return;
             }
             #endif

             marking = sGlobalChunks.popJobOrFinish(marking,mThreadId);
             if (!marking)
                break;

             if (marking->count==MarkChunk::OBJ_ARRAY_JOB)
             {
                int n = marking->arrayElements;
                hx::Object **elems = marking->arrayBase;
                marking->count = 0;
                MarkObjectArray(elems, n, this);
                continue;
             }
          }

          while(marking)
          {
             hx::Object *obj = marking->pop();
             if (obj)
             {
                obj->__Mark(this);
                #ifdef HX_MULTI_THREAD_MARKING
                // Load balance
                if (sLazyThreads && marking->count>32)
                {
                   MarkChunk *c = sGlobalChunks.alloc();
                   marking->count -= 16;
                   c->count = 16;
                   memcpy( c->stack, marking->stack + marking->count, 16*sizeof(hx::Object *));
                   sGlobalChunks.pushJob(c,false);
                }
                #ifdef PROFILE_THREAD_USAGE
                sThreadMarkCount[mThreadId]++;
                #endif
                #endif
             }
             else
                break;
          }
       }
    }
};


/*
void MarkerReleaseWorkerLocked( )
{
   //printf("Release...\n");
   for(int i=0;i<sAllThreads;i++)
   {
      if ( ! (sRunningThreads & (1<<i) ) )
      {
         //printf("Wake %d\n",i);
         sRunningThreads |= (1<<i);
         sThreadWake[i]->Set();
         return;
      }
   }
}
*/



#ifdef HXCPP_DEBUG
static bool breakOnce = 1;
void MarkSetMember(const char *inName,hx::MarkContext *__inCtx)
{
   if (gCollectTrace)
      __inCtx->SetMember(inName);
}

void MarkPushClass(const char *inName,hx::MarkContext *__inCtx)
{
   if (gCollectTrace)
      __inCtx->PushClass(inName);
}

void MarkPopClass(hx::MarkContext *__inCtx)
{
   if (gCollectTrace)
      __inCtx->PopClass();
}
#endif




struct AutoMarkPush
{
   hx::MarkContext *mCtx;
   AutoMarkPush(hx::MarkContext *ctx, const char *cls, const char *member)
   {
      #ifdef HXCPP_DEBUG
      mCtx = ctx;
      MarkPushClass(cls,mCtx);
      MarkSetMember(member,mCtx);
      #endif
   }
   ~AutoMarkPush()
   {
      #ifdef HXCPP_DEBUG
      MarkPopClass(mCtx);
      #endif
   }
};






void MarkAllocUnchecked(void *inPtr,hx::MarkContext *__inCtx)
{
   #ifdef PROFILE_COLLECT
   sAllocMarks++;
   #endif

   size_t ptr_i = ((size_t)inPtr)-sizeof(int);
   unsigned int flags =  *((unsigned int *)ptr_i);

   #ifdef HXCPP_GC_CONCURRENT
   // Verify pass: a raw alloc (string buffer / array data) reached from roots
   // yet left white by the concurrent mark = missed. Report (and it gets marked).
   if (sInConcurrentVerifyPass)
      ConcurrentVerifyReportRaw(inPtr, (int)(flags & 0xffff));
   #endif

   #ifdef HXCPP_GC_NURSERY
   if (!(flags & 0xff000000))
   {
      #ifdef HXCPP_GC_CONCURRENT
      // Concurrent cycle: an all-zero header is a pre-cycle large nursery
      //  alloc (size at [-2]) or a stale view of an allocate-black object -
      //  setting the byte is correct for the former, harmless for the
      //  latter.  Otherwise this is a real pre-cycle nursery alloc: fall
      //  through and promote it (CAS/idempotent writes make that safe
      //  concurrently).
      if (hx::gConcurrentGcMarkActive && !flags)
      {
         ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;
         return;
      }
      #endif

      #ifdef HX_GC_VERIFY_GENERATIONAL
      if (sGcVerifyGenerational)
      {
         printf("Nursery alloc escaped generational collection %p\n", inPtr);
         DebuggerTrap();
      }
      #endif

      int size = flags & 0xffff;
      // Size will be 0 for large allocs -> no need to mark block
      if (size)
      {
         int start = (int)(ptr_i & IMMIX_BLOCK_OFFSET_MASK);
         int startRow = start>>IMMIX_LINE_BITS;
         int blockId = *(BlockIdType *)(ptr_i & IMMIX_BLOCK_BASE_MASK);
         BlockDataInfo *info = (*gBlockInfo)[blockId];

         int endRow = (start + size + sizeof(int) + IMMIX_LINE_LEN-1)>>IMMIX_LINE_BITS;
         *(unsigned int *)ptr_i = flags = (flags & IMMIX_HEADER_PRESERVE) |
                                          (endRow -startRow) |
                                          (size<<IMMIX_ALLOC_SIZE_SHIFT) |
                                          gMarkID;

         unsigned int *pos = info->allocStart + startRow;
         unsigned int val = *pos;
         while(_hx_atomic_compare_exchange((volatile int *)pos, val,val|gImmixStartFlag[start&127]) != val)
            val = *pos;

         #ifdef HXCPP_GC_GENERATIONAL
         info->mHasSurvivor = true;
         #endif
      }
      else
      {
         // Large nursury object
         ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;
      }
   }
   else
   #endif
   {
      #ifdef HX_GC_VERIFY_GENERATIONAL
      if (sGcVerifyGenerational && ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] != gPrevByteMarkID)
      {
         printf("Alloc missed int generational collection %p\n", inPtr);
         DebuggerTrap();
      }
      #endif
      ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;
   }

   int rows = flags & IMMIX_ALLOC_ROW_COUNT;
   if (rows)
   {
      #if HXCPP_GC_DEBUG_LEVEL>0
      if ( ((ptr_i & IMMIX_BLOCK_OFFSET_MASK)>>IMMIX_LINE_BITS) + rows > IMMIX_LINES) DebuggerTrap();
      #endif

      char *block = (char *)(ptr_i & IMMIX_BLOCK_BASE_MASK);
      char *rowMark = block + ((ptr_i & IMMIX_BLOCK_OFFSET_MASK)>>IMMIX_LINE_BITS);
      #ifdef HXCPP_GC_CONCURRENT
      if (hx::gConcurrentGcMarkActive)
         rowMark = (char *)ConcurrentShadowRow(ptr_i);
      #endif
      *rowMark = 1;
      if (rows>1)
      {
         rowMark[1] = 1;
         if (rows>2)
         {
            rowMark[2] = 1;
            if (rows>3)
            {
               rowMark[3] = 1;
               for(int r=4; r<rows; r++)
                  rowMark[r]=1;
            }
         }
      }

   // MARK_ROWS_UNCHECKED_END
   }
}

void MarkObjectAllocUnchecked(hx::Object *inPtr,hx::MarkContext *__inCtx)
{
   #ifdef HXCPP_GC_CONCURRENT
   // Reaching here during the verify pass means this reachable object was left
   // white by the concurrent mark (its callers gate out already-marked objects).
   if (sInConcurrentVerifyPass)
      ConcurrentVerifyReport(inPtr);
   #endif
   size_t ptr_i = ((size_t)inPtr)-sizeof(int);
   unsigned int flags =  *((unsigned int *)ptr_i);
   #ifdef HXCPP_GC_NURSERY
   if (!(flags & 0xff000000))
   {
      #ifdef HXCPP_GC_CONCURRENT
      // See MarkAllocUnchecked - only all-zero headers are skipped; real
      //  pre-cycle nursery objects are promoted concurrently
      if (hx::gConcurrentGcMarkActive && !flags)
      {
         ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;
         return;
      }
      #endif

      #if defined(HX_GC_VERIFY_GENERATIONAL)
         if (sGcVerifyGenerational)
         {
            printf("Nursery object escaped generational collection %p\n", inPtr);
            DebuggerTrap();
         }
      #endif


      int size = flags & 0xffff;
      int start = (int)(ptr_i & IMMIX_BLOCK_OFFSET_MASK);
      int startRow = start>>IMMIX_LINE_BITS;
      int blockId = *(BlockIdType *)(ptr_i & IMMIX_BLOCK_BASE_MASK);
      BlockDataInfo *info = (*gBlockInfo)[blockId];

      int endRow = (start + size + sizeof(int) + IMMIX_LINE_LEN-1)>>IMMIX_LINE_BITS;
      *(unsigned int *)ptr_i = flags = (flags & IMMIX_HEADER_PRESERVE) |
                                       (endRow -startRow) |
                                       (size<<IMMIX_ALLOC_SIZE_SHIFT) |
                                       gMarkID;

      unsigned int *pos = info->allocStart + startRow;
      unsigned int val = *pos;
      while(_hx_atomic_compare_exchange( (volatile int *)pos, val, val|gImmixStartFlag[start&127]) != val)
         val = *pos;
      #ifdef HXCPP_GC_GENERATIONAL
      info->mHasSurvivor = true;
      #endif
   }
   else
   #endif
      ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;

   int rows = flags & IMMIX_ALLOC_ROW_COUNT;
   if (rows)
   {
      char *block = (char *)(ptr_i & IMMIX_BLOCK_BASE_MASK);
      char *rowMark = block + ((ptr_i & IMMIX_BLOCK_OFFSET_MASK)>>IMMIX_LINE_BITS);
      #ifdef HXCPP_GC_CONCURRENT
      if (hx::gConcurrentGcMarkActive)
         rowMark = (char *)ConcurrentShadowRow(ptr_i);
      #endif
      #if HXCPP_GC_DEBUG_LEVEL>0
      if ( ((ptr_i & IMMIX_BLOCK_OFFSET_MASK)>>IMMIX_LINE_BITS) + rows > IMMIX_LINES) DebuggerTrap();
      #endif

      *rowMark = 1;
      if (rows>1)
      {
         rowMark[1] = 1;
         if (rows>2)
         {
            rowMark[2] = 1;
            if (rows>3)
            {
               rowMark[3] = 1;
               for(int r=4; r<rows; r++)
                  rowMark[r]=1;
            }
         }
      }

      if (flags & IMMIX_ALLOC_IS_CONTAINER)
      {
         #ifdef PROFILE_COLLECT
         sObjectMarks++;
         #endif

         #ifdef HXCPP_DEBUG
            if (gCollectTrace && gCollectTrace==inPtr->__GetClass().GetPtr())
            {
               gCollectTraceCount++;
               if (gCollectTraceDoPrint)
                   __inCtx->Trace();
            }

            // Recursive mark so stack stays intact..
            #if (HXCPP_GC_DEBUG_LEVEL>0)
            inPtr->__Mark(__inCtx);
            #else
            if (gCollectTrace)
               inPtr->__Mark(__inCtx);
            else
               __inCtx->pushObj(inPtr);
            #endif
         #else // Not debug

            // There is a slight performance gain by calling recursively, but you
            //   run the risk of stack overflow.  Also, a parallel mark algorithm could be
            //   done when the marking is stack based.
            //inPtr->__Mark(__inCtx);
            #if (HXCPP_GC_DEBUG_LEVEL>0)
            inPtr->__Mark(__inCtx);
            #else
            __inCtx->pushObj(inPtr);
            #endif
        #endif
      }
      else
      {
         #ifdef PROFILE_COLLECT
         sAllocMarks++;
         #endif
      }

   // MARK_ROWS_UNCHECKED_END
   }
}


void MarkObjectArray(hx::Object **inPtr, int inLength, hx::MarkContext *__inCtx)
{
   hx::Object *tmp;

   int extra = inLength & 0x0f;
   for(int i=0;i<extra;i++)
      if (inPtr[i]) MarkObjectAlloc(inPtr[i],__inCtx);
   if (inLength==extra)
      return;

   inLength -= extra;
   hx::Object **ptrI = inPtr + extra;
   hx::Object **end = ptrI + inLength;


   #define MARK_PTR_I \
   tmp = *ptrI++; \
   if (tmp) MarkObjectAlloc(tmp,__inCtx);



   #ifdef HX_MULTI_THREAD_MARKING
   if (sAllThreads && inLength>4096)
   {
      hx::Object **dishOffEnd = end - 4096;
      while(ptrI<end)
      {
         // Are the other threads slacking off?
         if ((sRunningThreads != sAllThreads) && ptrI<dishOffEnd)
         {
            ptrI += sGlobalChunks.takeArrayJob(ptrI, end-ptrI);
         }
         else
         {
            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;

            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;

            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;

            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;
            MARK_PTR_I;
         }
      }
   }
   else
   #endif
   {
      while(ptrI<end)
      {
         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;

         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;

         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;

         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;
         MARK_PTR_I;
      }
   }
}

void MarkStringArray(String *inPtr, int inLength, hx::MarkContext *__inCtx)
{
   #if 0
   if (MAX_GC_THREADS>1 && sAllThreads && inLength>4096)
   {
      int extra = inLength & 0x0f;
      for(int i=0;i<extra;i++)
         if (inPtr[i]) MarkObjectAlloc(inPtr[i],__inCtx);

      hx::Object **ptrI = inPtr + extra;
      hx::Object **end = ptrI + (inLength& ~0x0f);
      hx::Object **dishOffEnd = end - 4096;
      while(ptrI<end)
      {
         // Are the other threads slacking off?
         if ((sRunningThreads != sAllThreads) && ptrI<dishOffEnd)
         {
            ptrI += sGlobalChunks.takeArrayJob(ptrI, end-ptrI);
         }

         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
         if (*ptrI) MarkObjectAlloc(*ptrI,__inCtx); ptrI++;
      }
   }
   else
   #endif
   {
      for(int i=0;i<inLength;i++)
      {
         const char *str = inPtr[i].raw_ptr();
         HX_MARK_STRING(str);
      }
   }
}

#ifdef HXCPP_DEBUG
#define FILE_SCOPE
#else
#define FILE_SCOPE static
#endif

// --- Roots -------------------------------

FILE_SCOPE std::mutex* sGCRootLock = nullptr;
typedef hx::UnorderedSet<hx::Object **> RootSet;
HX_IMMORTAL(RootSet, sgRootSet);

typedef hx::UnorderedMap<void *,int> OffsetRootSet;
static OffsetRootSet *sgOffsetRootSet=0;

void GCAddRoot(hx::Object **inRoot)
{
   std::lock_guard<std::mutex> lock(*sGCRootLock);
   sgRootSet.insert(inRoot);
}

void GCRemoveRoot(hx::Object **inRoot)
{
   std::lock_guard<std::mutex> lock(*sGCRootLock);
   sgRootSet.erase(inRoot);
}


void GcAddOffsetRoot(void *inRoot, int inOffset)
{
   std::lock_guard<std::mutex> lock(*sGCRootLock);
   if (!sgOffsetRootSet)
      sgOffsetRootSet = new OffsetRootSet();
   (*sgOffsetRootSet)[inRoot] = inOffset;
}

void GcSetOffsetRoot(void *inRoot, int inOffset)
{
   std::lock_guard<std::mutex> lock(*sGCRootLock);
   (*sgOffsetRootSet)[inRoot] = inOffset;
}

void GcRemoveOffsetRoot(void *inRoot)
{
   std::lock_guard<std::mutex> lock(*sGCRootLock);
   OffsetRootSet::iterator r = sgOffsetRootSet->find(inRoot);
   sgOffsetRootSet->erase(r);
}




// --- Finalizers -------------------------------


class WeakRef;
typedef hx::QuickVec<WeakRef *> WeakRefs;

FILE_SCOPE std::mutex *sFinalizerLock = 0;
HX_IMMORTAL_FILE_SCOPE(WeakRefs, sWeakRefs);

class WeakRef : public hx::Object
{
public:
   HX_IS_INSTANCE_OF enum { _hx_ClassId = hx::clsIdWeakRef };

   WeakRef(Dynamic inRef)
   {
      mRef = inRef;
      if (mRef.mPtr)
      {
         std::lock_guard<std::mutex> lock(*sFinalizerLock);
         sWeakRefs.push(this);
      }
   }

   // Don't mark our ref !

   #ifdef HXCPP_VISIT_ALLOCS
   void __Visit(hx::VisitContext *__inCtx) HXCPP_OVERRIDE { HX_VISIT_MEMBER(mRef); }
   #endif

   Dynamic mRef;
};



typedef hx::QuickVec<InternalFinalizer *> FinalizerList;

FILE_SCOPE FinalizerList *sgFinalizers = 0;

typedef hx::UnorderedMap<hx::Object *,hx::finalizer> FinalizerMap;
HX_IMMORTAL_FILE_SCOPE(FinalizerMap, sFinalizerMap);

typedef void (*HaxeFinalizer)(Dynamic);
typedef hx::UnorderedMap<hx::Object *,HaxeFinalizer> HaxeFinalizerMap;
HX_IMMORTAL_FILE_SCOPE(HaxeFinalizerMap, sHaxeFinalizerMap);

HX_IMMORTAL_GLOBAL(hx::QuickVec<int>, sFreeObjectIds);
typedef hx::UnorderedMap<hx::Object *,int> ObjectIdMap;
typedef hx::QuickVec<hx::Object *> IdObjectMap;
HX_IMMORTAL_FILE_SCOPE(ObjectIdMap, sObjectIdMap);
HX_IMMORTAL_FILE_SCOPE(IdObjectMap, sIdObjectMap);

typedef hx::UnorderedSet<hx::Object *> MakeZombieSet;
HX_IMMORTAL_FILE_SCOPE(MakeZombieSet, sMakeZombieSet);

typedef hx::QuickVec<hx::Object *> ZombieList;
HX_IMMORTAL_FILE_SCOPE(ZombieList, sZombieList);

typedef hx::QuickVec<hx::HashRoot *> WeakHashList;
HX_IMMORTAL_FILE_SCOPE(WeakHashList, sWeakHashList);


InternalFinalizer::InternalFinalizer(hx::Object *inObj, finalizer inFinalizer)
{
   mValid = true;
   mObject = inObj;
   mFinalizer = inFinalizer;

   // Ensure this survives generational collect
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   sgFinalizers->push(this);
}

#ifdef HXCPP_VISIT_ALLOCS
void InternalFinalizer::Visit(VisitContext *__inCtx)
{
   HX_VISIT_OBJECT(mObject);
}
#endif

void InternalFinalizer::Detach()
{
   mValid = false;
}

void FindZombies(MarkContext &inContext)
{
   for(MakeZombieSet::iterator i=sMakeZombieSet.begin(); i!=sMakeZombieSet.end(); )
   {
      hx::Object *obj = *i;
      MakeZombieSet::iterator next = i;
      ++next;

      unsigned char mark = ((unsigned char *)obj)[HX_ENDIAN_MARK_ID_BYTE];
      if ( mark!=gByteMarkID )
      {
         sZombieList.push(obj);
         sMakeZombieSet.erase(i);

         // Mark now to prevent secondary zombies...
         inContext.init();
         hx::MarkObjectAlloc(obj , &inContext );
         inContext.processMarkStack();
      }

      i = next;
   }
}

bool IsWeakRefValid(const HX_CHAR *inPtr)
{
   unsigned char mark = ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE];

    // Special case of member closure - check if the 'this' pointer is still alive
   return  mark==gByteMarkID;
}

bool IsWeakRefValid(hx::Object *inPtr)
{
   unsigned char mark = ((unsigned char *)inPtr)[HX_ENDIAN_MARK_ID_BYTE];

    // Special case of member closure - check if the 'this' pointer is still alive
    bool isCurrent = mark==gByteMarkID;
    if ( !isCurrent && inPtr->__GetType()==vtFunction)
    {
        hx::Object *thiz = (hx::Object *)inPtr->__GetHandle();
        if (thiz)
        {
            mark = ((unsigned char *)thiz)[HX_ENDIAN_MARK_ID_BYTE];
            if (mark==gByteMarkID)
            {
               // The object is still alive, so mark the closure and continue
               MarkAlloc(inPtr,0);
               return true;
            }
         }
    }
    return isCurrent;
}

static void someHackyFunc(hx::Object *)
{
}

static void (*hackyFunctionCall)(hx::Object *) = someHackyFunc;

struct Finalizable
{
   union
   {
      _hx_member_finalizer member;
      _hx_alloc_finalizer  alloc;
   };
   void *base;
   bool pin;
   bool isMember;

   Finalizable(hx::Object *inBase, _hx_member_finalizer inMember, bool inPin)
   {
      base = inBase;
      member = inMember;
      pin = inPin;
      isMember = true;
   }

   Finalizable(void *inBase, _hx_alloc_finalizer inAlloc, bool inPin)
   {
      base = inBase;
      alloc = inAlloc;
      pin = inPin;
      isMember = false;
   }
   void run()
   {
      if (isMember)
      {
         hx::Object *object = (hx::Object *)base;
         // I can't tell if it is msvc over-optimizing this code, to I am not
         //  quite calling things right, but this seems to fix it...
         hackyFunctionCall(object);
         (object->*member)();
      }
      else
         alloc( base );
   }
};
typedef hx::QuickVec< Finalizable > FinalizableList;
HX_IMMORTAL_FILE_SCOPE(FinalizableList, sFinalizableList);


static double tFinalizers;
static int finalizerCount;
static int localCount;
static int localObjects;
static int localAllocs;
static int rootObjects;
static int rootAllocs;

void RunFinalizers()
{
   finalizerCount = 0;

   FinalizerList &list = *sgFinalizers;
   int idx = 0;
   while(idx<list.size())
   {
      InternalFinalizer *f = list[idx];
      if (!f->mValid)
      {
         list.qerase(idx);
         delete f;
      }
      else if (((unsigned char *)(f->mObject))[HX_ENDIAN_MARK_ID_BYTE] != gByteMarkID)
      {
         if (f->mFinalizer)
         {
            f->mFinalizer(f->mObject);
            finalizerCount++;
         }
         list.qerase(idx);
         delete f;
      }
      else
      {
         idx++;
      }
   }

   idx = 0;
   while(idx<sFinalizableList.size())
   {
      Finalizable &f = sFinalizableList[idx];
      unsigned char mark = ((unsigned char *)f.base)[HX_ENDIAN_MARK_ID_BYTE];
      if ( mark!=gByteMarkID )
      {
         finalizerCount++;
         f.run();
         sFinalizableList.qerase(idx);
      }
      else
         idx++;
   }

   for(FinalizerMap::iterator i=sFinalizerMap.begin(); i!=sFinalizerMap.end(); )
   {
      hx::Object *obj = i->first;
      FinalizerMap::iterator next = i;
      ++next;

      unsigned char mark = ((unsigned char *)obj)[HX_ENDIAN_MARK_ID_BYTE];
      if ( mark!=gByteMarkID )
      {
         finalizerCount++;
         // Remove the entry before running the finalizer: a finalizer may unregister
         // itself (ZLibCompress/ZLibUncompress::close() call _hx_set_finalizer(this, nullptr)),
         // which erased this entry a second time and corrupted the map
         hx::finalizer finalizer = i->second;
         sFinalizerMap.erase(i);
         (*finalizer)(obj);
      }

      i = next;
   }


   for(HaxeFinalizerMap::iterator i=sHaxeFinalizerMap.begin(); i!=sHaxeFinalizerMap.end(); )
   {
      hx::Object *obj = i->first;
      HaxeFinalizerMap::iterator next = i;
      ++next;

      unsigned char mark = ((unsigned char *)obj)[HX_ENDIAN_MARK_ID_BYTE];
      if ( mark!=gByteMarkID )
      {
         finalizerCount++;
         // Same as above: erase first, the finalizer may unregister itself
         HaxeFinalizer finalizer = i->second;
         sHaxeFinalizerMap.erase(i);
         (*finalizer)(obj);
      }

      i = next;
   }

   MEM_STAMP(hx::tFinalizers);

   for(ObjectIdMap::iterator i=sObjectIdMap.begin(); i!=sObjectIdMap.end(); )
   {
      ObjectIdMap::iterator next = i;
      next++;

      hx::Object *o = i->first;
      unsigned char mark = ((unsigned char *)o)[HX_ENDIAN_MARK_ID_BYTE];
      if ( mark!=gByteMarkID && !(((unsigned int *)o)[-1] & HX_GC_CONST_ALLOC_BIT))
      {
         sFreeObjectIds.push(i->second);
         sIdObjectMap[i->second] = 0;
         sObjectIdMap.erase(i);
      }

      i = next;
   }

   for(int i=0;i<sWeakHashList.size();    )
   {
      HashRoot *ref = sWeakHashList[i];
      unsigned char mark = ((unsigned char *)ref)[HX_ENDIAN_MARK_ID_BYTE];
      // Object itself is gone - no need to worry about that again
      if ( mark!=gByteMarkID )
      {
         sWeakHashList.qerase(i);
         // no i++ ...
      }
      else
      {
         ref->updateAfterGc();
         i++;
      }
   }



   for(int i=0;i<sWeakRefs.size();    )
   {
      WeakRef *ref = sWeakRefs[i];
      unsigned char mark = ((unsigned char *)ref)[HX_ENDIAN_MARK_ID_BYTE];
      // Object itself is gone ...
      if ( mark!=gByteMarkID )
      {
         sWeakRefs.qerase(i);
         // no i++ ...
      }
      else
      {
         // what about the reference?
         hx::Object *r = ref->mRef.mPtr;
         unsigned char mark = ((unsigned char *)r)[HX_ENDIAN_MARK_ID_BYTE];

         // Special case of member closure - check if the 'this' pointer is still alive
         if ( mark!=gByteMarkID && r->__GetType()==vtFunction)
         {
            hx::Object *thiz = (hx::Object *)r->__GetHandle();
            if (thiz)
            {
               mark = ((unsigned char *)thiz)[HX_ENDIAN_MARK_ID_BYTE];
               if (mark==gByteMarkID)
               {
                  // The object is still alive, so mark the closure and continue
                  MarkAlloc(r,0);
               }
            }
         }

         if ( mark!=gByteMarkID )
         {
            ref->mRef.mPtr = 0;
            sWeakRefs.qerase(i);
         }
         else
            i++;
      }
   }
}

// Callback finalizer on non-abstract type;
void  GCSetFinalizer( hx::Object *obj, hx::finalizer f )
{
   if (!obj)
      throw Dynamic(HX_CSTRING("set_finalizer - invalid null object"));
   if (((unsigned int *)obj)[-1] & HX_GC_CONST_ALLOC_BIT)
      throw Dynamic(HX_CSTRING("set_finalizer - invalid const object"));

   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   if (f==0)
   {
      FinalizerMap::iterator i = sFinalizerMap.find(obj);
      if (i!=sFinalizerMap.end())
         sFinalizerMap.erase(i);
   }
   else
      sFinalizerMap[obj] = f;
}


// Callback finalizer on non-abstract type;
void  GCSetHaxeFinalizer( hx::Object *obj, HaxeFinalizer f )
{
   if (!obj)
      throw Dynamic(HX_CSTRING("set_finalizer - invalid null object"));
   if (((unsigned int *)obj)[-1] & HX_GC_CONST_ALLOC_BIT)
      throw Dynamic(HX_CSTRING("set_finalizer - invalid const object"));

   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   if (f==0)
   {
      HaxeFinalizerMap::iterator i = sHaxeFinalizerMap.find(obj);
      if (i!=sHaxeFinalizerMap.end())
         sHaxeFinalizerMap.erase(i);
   }
   else
      sHaxeFinalizerMap[obj] = f;
}

void GCDoNotKill(hx::Object *inObj)
{
   if (!inObj)
      throw Dynamic(HX_CSTRING("doNotKill - invalid null object"));
   if (((unsigned int *)inObj)[-1] & HX_GC_CONST_ALLOC_BIT)
      throw Dynamic(HX_CSTRING("doNotKill - invalid const object"));

   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   sMakeZombieSet.insert(inObj);
}

hx::Object *GCGetNextZombie()
{
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   if (sZombieList.empty())
      return 0;
   hx::Object *result = sZombieList.pop();
   return result;
}

void RegisterWeakHash(HashBase<String> *inHash)
{
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   sWeakHashList.push(inHash);
}

void RegisterWeakHash(HashBase<Dynamic> *inHash)
{
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   sWeakHashList.push(inHash);
}



void InternalEnableGC(bool inEnable)
{
   //printf("Enable %d\n", sgInternalEnable);
   sgInternalEnable = inEnable;
}

bool IsConstAlloc(const void *inData)
{
   unsigned int *header = (unsigned int *)inData;
   return header[-1] & HX_GC_CONST_ALLOC_BIT;
}

void *InternalCreateConstBuffer(const void *inData,int inSize,bool inAddStringHash)
{
   bool addHash = inAddStringHash && inSize>0;

   int *result = (int *)HxAlloc(inSize + sizeof(int) + (addHash ? sizeof(int):0) );
   if (addHash)
   {
      unsigned int hash = 0;
      if (inData)
         for(int i=0;i<inSize-1;i++)
            hash = hash*223 + ((unsigned char *)inData)[i];

      //*((unsigned int *)((char *)result + inSize + sizeof(int))) = hash;
      *result++ = hash;
      *result++ = HX_GC_CONST_ALLOC_BIT | HX_GC_STRING_HASH;
   }
   else
   {
      *result++ = HX_GC_CONST_ALLOC_BIT;
   }

   if (inData)
   {
      memcpy(result,inData,inSize);
   }
   else if (inSize)
   {
      ZERO_MEM(result,inSize);
   }

   return result;
}

// Used when the allocation size is zero for a non-null pointer
void *emptyAlloc = InternalCreateConstBuffer(0,0,false);


} // namespace hx


hx::Object *__hxcpp_weak_ref_create(Dynamic inObject)
{
   return new hx::WeakRef(inObject);
}

hx::Object *__hxcpp_weak_ref_get(Dynamic inRef)
{
   #ifdef HXCPP_DEBUG
   hx::WeakRef *ref = dynamic_cast<hx::WeakRef *>(inRef.mPtr);
   #else
   hx::WeakRef *ref = static_cast<hx::WeakRef *>(inRef.mPtr);
   #endif
   return ref->mRef.mPtr;
}


// --- GlobalAllocator -------------------------------------------------------

typedef hx::QuickVec<BlockDataInfo *> BlockList;

typedef hx::QuickVec<unsigned int *> LargeList;

enum MemType { memUnmanaged, memBlock, memLarge };




#ifdef HXCPP_VISIT_ALLOCS
class AllocCounter : public hx::VisitContext
{
public:
   int count;

   AllocCounter() { count = 0; }

   void visitObject(hx::Object **ioPtr) HXCPP_OVERRIDE { count ++; }
   void visitAlloc(void **ioPtr) HXCPP_OVERRIDE { count ++; }
};


#endif


class GlobalAllocator *sGlobalAlloc = 0;


inline bool SortByBlockPtr(BlockDataInfo *inA, BlockDataInfo *inB)
{
   return inA->mPtr < inB->mPtr;
}

struct MoveBlockJob
{
   BlockList blocks;
   int from;
   int to;

   MoveBlockJob(BlockList &inAllBlocks)
   {
      blocks.setSize(inAllBlocks.size());
      memcpy(&blocks[0], &inAllBlocks[0], inAllBlocks.size()*sizeof(void*));

      std::sort(&blocks[0], &blocks[0]+blocks.size(), SortMoveOrder );
      from = 0;
      to = blocks.size()-1;
   }

   BlockDataInfo *getFrom()
   {
      while(true)
      {
         if (from>=to)
         {
            //printf("Caught up!\n");
            return 0;
         }
         #ifndef HXCPP_GC_DEBUG_ALWAYS_MOVE
         // Pinned / full
         if (blocks[from]->mMoveScore<2)
         {
            //printf("All other blocks good!\n");
            while(from<to)
            {
               //printf("Ignore DEFRAG %p ... %p\n", blocks[from]->mPtr, blocks[from]->mPtr+1);
               from++;
            }
            return 0;
         }
         #endif
         if (blocks[from]->mPinned)
         {
            //printf("PINNED DEFRAG %p ... %p\n", blocks[from]->mPtr, blocks[from]->mPtr+1);
            from++;
         }
         else // Found one...
            break;
      }
      //printf("From block %d (id=%d)\n", from, blocks[from]->mId);
      BlockDataInfo *result = blocks[from++];
      ////printf("FROM DEFRAG %p ... %p\n", result->mPtr, result->mPtr + 1 );
      return result;
   }
   BlockDataInfo *getTo()
   {
      if (from>=to)
      {
         //printf("No more room!\n");
         return 0;
      }
      //printf("To block %d (id=%d)\n", to, blocks[to]->mId);
      BlockDataInfo *result = blocks[to--];
      //printf("TO DEFRAG %p ... %p\n", result->mPtr, result->mPtr + 1 );
      return result;
   }
};


#ifndef HX_MEMORY_H_OVERRIDE

#if 0
static hx::QuickVec<void *> sBlockPool;
static int gcBlockAllocs = 0;

void *HxAllocGCBlock(size_t size)
{
   if (sBlockPool.size())
      return sBlockPool.pop();
   gcBlockAllocs++;
   GCLOG("===========================================> New Chunk (%d)\n", gcBlockAllocs);
   return HxAlloc(size);
}

void HxFreeGCBlock(void *p)
{
   sBlockPool.push(p);
}

#else

#ifdef HX_GC_FIXED_BLOCKS
unsigned char *chunkData = 0;
void *HxAllocGCBlock(size_t inSize)
{
   if (!chunkData)
   {
      size_t size = 65536;
      size *= IMMIX_BLOCK_SIZE;
      #if defined(HX_WINDOWS) && defined(HXCPP_M64)
      chunkData = (unsigned char *)0x100000000;
      VirtualAlloc(chunkData,size,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
      #else
      chunkData = (unsigned char *)HxAlloc(size);
      size_t ptr_i = (size_t)(chunkData+0xffff) & ~((size_t)0xffff);
      chunkData = (unsigned char *)ptr_i;
      #endif
      //printf("Using fixed blocks %p...%p\n", chunkData, chunkData+size);
   }
   void *result = chunkData;
   //printf(" %p\n", result);
   chunkData += inSize;
   return result;
}
void HxFreeGCBlock(void *p)
{
   printf("todo - HX_GC_FIXED_BLOCKS %p\n",p);
}
#else
void *HxAllocGCBlock(size_t size) { return HxAlloc(size); }
void HxFreeGCBlock(void *p) { HxFree(p); }
#endif

#endif

#endif // HX_MEMORY_H_OVERRIDE


//#define VERIFY_STACK_READ

#ifdef VERIFY_STACK_READ
// Just have something to do...
int gVerifyVoidCount = 0;
void VerifyStackRead(int *inBottom, int *inTop)
{
   #ifdef HXCPP_STACK_UP
   int *start = inTop-1;
   inTop = inBottom+1;
   inBottom = start;
   #endif

   int n = inTop - inBottom;
   int check = std::min(n,5);
   for(int c=0;c<check;c++)
   {
      if (inBottom[c]==0)
         gVerifyVoidCount++;
      if (inTop[-1-c]==0)
         gVerifyVoidCount++;
   }
}
#endif

// TODO - work out best size based on cache size?
#ifdef HXCPP_GC_BIG_BLOCKS
static int sMinZeroQueueSize = 4;
static int sMaxZeroQueueSize = 16;
#else
static int sMinZeroQueueSize = 8;
static int sMaxZeroQueueSize = 32;
#endif

#define BLOCK_OFSIZE_COUNT 12


class GlobalAllocator
{
   enum { LOCAL_POOL_SIZE = 2 };

public:
   GlobalAllocator()
   {
      memset((void *)mNextFreeBlockOfSize,0,sizeof(mNextFreeBlockOfSize));
      mRowsInUse = 0;
      mLargeAllocated = 0;
      mLargeSortedValid = false;
      mLargeAllocSpace = 40 << 20;
      mLargeAllocForceRefresh = mLargeAllocSpace;
      // Start at 1 Meg...
      mTotalAfterLastCollect = 1<<20;
      mCurrentRowsInUse = 0;
      mAllBlocksCount = 0;
      mGenerationalRetainEstimate = 0.5;
      for(int p=0;p<LOCAL_POOL_SIZE;p++)
         mLocalPool[p] = 0;

      createFreeList();
   }
   void AddLocal(LocalAllocator *inAlloc)
   {
      if (!gThreadStateChangeLock)
      {
         gThreadStateChangeLock = new std::recursive_mutex();
         gSpecialObjectLock = new std::mutex();
      }
      // Until we add ourselves, the collector will not wait
      //  on us - ie, we are assumed ot be in a GC free zone.
      std::lock_guard<std::recursive_mutex> lock(*gThreadStateChangeLock);
      mLocalAllocs.push(inAlloc);
      // TODO Attach debugger
   }

   bool ReturnToPoolLocked(LocalAllocator *inAlloc)
   {
      // Until we add ourselves, the colled will not wait
      //  on us - ie, we are assumed ot be in a GC free zone.
      for(int p=0;p<LOCAL_POOL_SIZE;p++)
      {
         if (!mLocalPool[p])
         {
            mLocalPool[p] = inAlloc;
            return true;
         }
      }
      // I told him we already got one
      return false;
   }

   LocalAllocator *GetPooledAllocator()
   {
      std::lock_guard<std::recursive_mutex> lock(*gThreadStateChangeLock);
      for(int p=0;p<LOCAL_POOL_SIZE;p++)
      {
         if (mLocalPool[p])
         {
            LocalAllocator *result = mLocalPool[p];
            mLocalPool[p] = 0;
            return result;
         }
      }
      return 0;
   }

   void RemoveLocalLocked(LocalAllocator *inAlloc)
   {
      // You should be in the GC free zone before you call this...
      if (!mLocalAllocs.qerase_val(inAlloc))
      {
         CriticalGCError("LocalAllocator removed without being added");
      }
   }

   void FreeLarge(void *inLarge)
   {
#ifdef HXCPP_TELEMETRY
       __hxt_gc_free_large(inLarge);
#endif

      ((unsigned char *)inLarge)[HX_ENDIAN_MARK_ID_BYTE] = 0;
      // AllocLarge will not lock this list unless it decides there is a suitable
      //  value, so we can't doa realloc without potentially crashing it.
      if (largeObjectRecycle.hasExtraCapacity(1))
      {
         unsigned int *blob = ((unsigned int *)inLarge) - 2;
         unsigned int size = *blob;
         mLargeListLock.lock();
         mLargeAllocated -= size;
         // Could somehow keep it in the list, but mark as recycled?
         mLargeList.qerase_val(blob);
         // We could maybe free anyhow?
         if (!largeObjectRecycle.hasExtraCapacity(1))
         {
            mLargeListLock.unlock();
            HxFree(blob);
            return;
         }
         largeObjectRecycle.push(blob);
         mLargeListLock.unlock();
      }
   }

   void *AllocLarge(int inSize, bool inClear)
   {
      if (hx::gPauseForCollect)
         __hxcpp_gc_safe_point();
      sgAllocationVolume += inSize;

      //Should we force a collect ? - the 'large' data are not considered when allocating objects
      // from the blocks, and can 'pile up' between smalll object allocations
      if ((inSize+mLargeAllocated > mLargeAllocForceRefresh) && sgInternalEnable)
      {
         #ifdef SHOW_MEM_EVENTS
         //GCLOG("Large alloc causing collection");
         #endif
         #ifdef HXCPP_GC_CONCURRENT
         if (sgConcurrentCycleActive)
            sgConcurrentAccelerate = true;   // keep allocating; remark sweeps large objects
         else
         #endif
         CollectFromThisThread(false,false);
      }

      inSize = (inSize +3) & ~3;

      if (inSize<<1 > mLargeAllocSpace)
         mLargeAllocSpace = inSize<<1;

      unsigned int *result = 0;
      #ifndef HXCPP_SINGLE_THREADED_APP
      bool do_lock = true;
      #else
      bool do_lock = false;
      #endif
      bool isLocked = false;


      if (largeObjectRecycle.size())
      {
         for(int i=0;i<largeObjectRecycle.size();i++)
         {
            if ( largeObjectRecycle[i][0] == inSize )
            {
               if (do_lock && !isLocked)
               {
                  mLargeListLock.lock();
                  isLocked = true;
                  if (  i>=largeObjectRecycle.size() || largeObjectRecycle[i][0] != inSize )
                     continue;
               }

               result = largeObjectRecycle[i];
               largeObjectRecycle.qerase(i);
               // You can use this to test race condition
               //Sleep(1);
               break;
            }
         }
      }

      if (!result)
         result = (unsigned int *)HxAlloc(inSize + sizeof(int)*2);

      if (!result)
      {
         #ifdef SHOW_MEM_EVENTS
         GCLOG("Large alloc failed - forcing collect\n");
         #endif

         if (isLocked)
         {
            mLargeListLock.unlock();
            isLocked = false;
         }

         CollectFromThisThread(true,true);
         result = (unsigned int *)HxAlloc(inSize + sizeof(int)*2);
      }

      if (!result)
      {
         GCLOG("Memory Exhausted!\n");
         DebuggerTrap();
      }

      if (inClear)
         ZERO_MEM(result, inSize + sizeof(int)*2);

      result[0] = inSize;
      #ifdef HXCPP_GC_NURSERY
         #ifdef HXCPP_GC_CONCURRENT
         // Allocate black while concurrent marking runs
         result[1] = hx::gConcurrentGcMarkActive ? (unsigned int)hx::gMarkID : 0;
         // Large allocations come from the system allocator, not pre-zeroed
         //  holes - make sure a racing marker can never observe pre-header
         //  garbage through a freshly published pointer
         if (hx::gConcurrentGcMarkActive)
            std::atomic_thread_fence(std::memory_order_release);
         #else
         result[1] = 0;
         #endif
      #else
      result[1] = hx::gMarkID;
      #endif

      if (do_lock && !isLocked)
         mLargeListLock.lock();

      mLargeList.push(result);
      mLargeAllocated += inSize;

      if (do_lock)
         mLargeListLock.unlock();

#ifdef HXCPP_TELEMETRY
      __hxt_gc_alloc(result + 2, inSize);
#endif

      return result+2;
   }

   void onMemoryChange(int inDelta, const char *inWhy)
   {
      if (hx::gPauseForCollect)
         __hxcpp_gc_safe_point();

      if (inDelta>0)
      {
         //Should we force a collect ? - the 'large' data are not considered when allocating objects
         // from the blocks, and can 'pile up' between smalll object allocations
         if (inDelta>0 && (inDelta+mLargeAllocated > mLargeAllocForceRefresh) && sgInternalEnable)
         {
            //GCLOG("onMemoryChange alloc causing collection");
            #ifdef HXCPP_GC_CONCURRENT
            if (sgConcurrentCycleActive)
               sgConcurrentAccelerate = true;
            else
            #endif
            CollectFromThisThread(false,false);
         }

         int rounded = (inDelta +3) & ~3;
   
         if (rounded<<1 > mLargeAllocSpace)
            mLargeAllocSpace = rounded<<1;
      }

      #ifndef HXCPP_SINGLE_THREADED_APP
      bool do_lock = true;
      #else
      bool do_lock = false;
      #endif

      if (do_lock)
         mLargeListLock.lock();

      mLargeAllocated += inDelta;

      if (do_lock)
         mLargeListLock.unlock();
   }

   // Gets a block with the 'zeroLock' acquired, which means the zeroing thread
   //  will leave it alone from now on
   //
   // This contains some "lock free" code that triggers the thread sanitizer.
   //  * mOwned can only be changed with the mZeroLock
   //  * mFreeBlocks may increase size, but it is not critical whether the mNextFreeBlockOfSize
   //     is increased since skipping only leads to a bit of extra searhing for the
   //     next allocation
   #if defined(__has_feature)
     #if __has_feature(thread_sanitizer)
      __attribute__((no_sanitize("thread")))
     #endif
   #endif
   BlockDataInfo *GetNextFree(int inRequiredBytes)
   {
      bool failedLock = true;
      int sizeSlot = inRequiredBytes>>IMMIX_LINE_BITS;
      if (sizeSlot>=BLOCK_OFSIZE_COUNT)
         sizeSlot = BLOCK_OFSIZE_COUNT-1;
      //volatile int &nextFreeBlock = mNextFreeBlockOfSize[sizeSlot];
      int nextFreeBlock = mNextFreeBlockOfSize[sizeSlot];
      while(failedLock && nextFreeBlock<mFreeBlocks.size())
      {
         failedLock = false;

         for(int i=nextFreeBlock; i<mFreeBlocks.size(); i++)
         {
             BlockDataInfo *info = mFreeBlocks[i];
             if (!info->mOwned && info->mMaxHoleSize>=inRequiredBytes)
             {
                // Acquire the zero-lock
                if (_hx_atomic_compare_exchange(&info->mZeroLock, 0, 1) == 0)
                {
                   // Acquire ownership...
                   if (info->mOwned)
                   {
                      // Someone else got it...
                      info->mZeroLock = 0;
                   }
                   else
                   {
                      info->mOwned = true;
                      #ifdef HXCPP_GC_CONCURRENT
                      info->mConcurrentOwnEpoch = sgConcurrentEpoch;
                      _hx_atomic_add(&sgFreeListClaimedLines, info->GetFreeRows());
                      #endif

                      // Increase the mNextFreeBlockOfSize
                      int idx = nextFreeBlock;
                      while(idx<mFreeBlocks.size() && mFreeBlocks[idx]->mOwned)
                      {
                         _hx_atomic_compare_exchange(mNextFreeBlockOfSize+sizeSlot, idx, idx+1);
                         idx++;
                      }

                      if (sgThreadPoolJob==tpjAsyncZeroJit)
                      {
                         if (info->mZeroed==ZEROED_THREAD)
                            onZeroedBlockDequeued();
                         #ifdef PROFILE_THREAD_USAGE
                         else
                         {
                            if (!info->mZeroed)
                               _hx_atomic_add(&sThreadZeroMisses, 1);
                         }
                         #endif
                       }

                      return info;
                   }
                 }
                 else if (!info->mOwned)
                 {
                    // Zeroing thread is currently working on this block
                    // Go to next one or spin around again
                    failedLock = true;
                 }
             }
         }
      }

      return 0;
   }

   inline size_t GetWorkingMemory()
   {
       return ((size_t)mAllBlocks.size()) << IMMIX_BLOCK_BITS;
   }

   // Making this function "virtual" is actually a (big) performance enhancement!
   // On the iphone, sjlj (set-jump-long-jump) exceptions are used, which incur a
   //  performance overhead.  It seems that the overhead in only in routines that call
   //  malloc/new.  This is not called very often, so the overhead should be minimal.
   //  However, gcc inlines this function!  requiring every alloc the have sjlj overhead.
   //  Making it virtual prevents the overhead.
   virtual bool AllocMoreBlocks(bool &outForceCompact, bool inJustBorrowing)
   {
      enum { newBlockCount = 1<<(IMMIX_BLOCK_GROUP_BITS) };

      #ifdef HXCPP_GC_CONCURRENT
      // The shadow row slab is sized at cycle start - do not allow block ids
      //  beyond its capacity while concurrent marking is running
      if (sgConcurrentCycleActive && gBlockInfo &&
            gBlockInfo->size() + newBlockCount > sgConcurrentShadowCapacity)
      {
         sgConcurrentAccelerate = true;
         outForceCompact = false;
         return false;
      }
      #endif

      #ifdef HXCPP_GC_MOVING
      if (!inJustBorrowing)
      {
         // Do compact next collect sooner
         if (sgTimeToNextTableUpdate>1)
         {
            #ifdef SHOW_FRAGMENTATION
              #ifdef SHOW_MEM_EVENTS_VERBOSE
                GCLOG("  alloc -> enable full collect\n");
              #endif
            #endif
            //sgTimeToNextTableUpdate = 1;
         }
      }
      #endif

      #ifndef HXCPP_GC_BIG_BLOCKS
      // Currently, we only have 2 bytes for a block header
      if (mAllBlocks.size()+newBlockCount >= 0xfffe )
      {
         #if defined(SHOW_MEM_EVENTS) || defined(SHOW_FRAGMENTATION)
         GCLOG("Block id count used - collect");
         #endif
         // The problem is we are out of blocks, not out of memory
         outForceCompact = false;
         return false;
      }
      #endif

      // Find spare group...
      int gid = -1;
      for(int i=0;i<gAllocGroups.size();i++)
         if (!gAllocGroups[i].alloc)
         {
            gid = i;
            break;
         }
      if (gid<0)
      {
         if (!gAllocGroups.safeReserveExtra(1))
         {
            outForceCompact = true;
            return false;
         }
         gid = gAllocGroups.next();
         gAllocGroups[gid].alloc = 0;
      }

      int n = 1<<IMMIX_BLOCK_GROUP_BITS;


      if (!mAllBlocks.safeReserveExtra(n) || !mFreeBlocks.hasExtraCapacity(n))
      {
         #ifdef HXCPP_GC_CONCURRENT
         // The free-list reserve is replenished by any collect's
         //  createFreeList - no need for a stop-the-world compaction
         outForceCompact = false;
         #else
         outForceCompact = true;
         #endif
         return false;
      }

      char *chunk = (char *)HxAllocGCBlock( 1<<(IMMIX_BLOCK_GROUP_BITS + IMMIX_BLOCK_BITS) );
      if (!chunk)
      {
         //DebuggerTrap();
         #ifdef SHOW_MEM_EVENTS
         GCLOG("Alloc failed - try collect\n");
         #endif
         outForceCompact = true;
         return false;
      }

      char *aligned = (char *)( (((size_t)chunk) + IMMIX_BLOCK_SIZE-1) & IMMIX_BLOCK_BASE_MASK);
      if (aligned!=chunk)
         n--;
      gAllocGroups[gid].alloc = chunk;
      gAllocGroups[gid].blocks = n;
      gAllocGroups[gid].clear();

      int newSize = mFreeBlocks.size();
      for(int i=0;i<n;i++)
      {
         BlockData *block = (BlockData *)(aligned + i*IMMIX_BLOCK_SIZE);
         BlockDataInfo *info = new BlockDataInfo(gid,block);

         mAllBlocks.push(info);
         mFreeBlocks.push(info);
      }
      #ifdef HXCPP_GC_CONCURRENT
      _hx_atomic_add(&sgFreeListLines, n*IMMIX_USEFUL_LINES);
      if (sgConcurrentCycleActive)
         sgCycleGrownBlocks += n;
      #endif
      std::stable_sort(&mAllBlocks[0], &mAllBlocks[0] + mAllBlocks.size(), SortByBlockPtr );
      mAllBlocksCount = mAllBlocks.size();
      for(int i=0;i<BLOCK_OFSIZE_COUNT;i++)
         mNextFreeBlockOfSize[i] = newSize;

      #ifdef HXCPP_GC_VERIFY
      VerifyBlockOrder();
      #endif

      #if defined(SHOW_MEM_EVENTS_VERBOSE) || defined(SHOW_FRAGMENTATION_BLOCKS)
      if (inJustBorrowing)
      {
         GCLOG("Borrow Blocks %d = %d k\n", mAllBlocks.size(), (mAllBlocks.size() << IMMIX_BLOCK_BITS)>>10);
      }
      else
      {
         GCLOG("Blocks %d = %d k\n", mAllBlocks.size(), (mAllBlocks.size() << IMMIX_BLOCK_BITS)>>10);
      }
      #endif


      return true;
   }

   bool allowMoreBlocks()
   {
      #ifdef HXCPP_GC_CONCURRENT
      // Allow the heap to grow during warmup (like the classic gcmFull start)
      //  and while a concurrent cycle is running, so the mutators are never
      //  forced to wait for the marker
      if (sgHeapGoal && GetWorkingMemory() >= HeapBlockLimit())
         return false;
      return sGcMode==gcmFull || sgConcurrentCycleActive || !sgConcurrentHadFirstCollect ||
               GetWorkingMemory() < sgConcurrentGrowthCap;
      #elif defined(HXCPP_GC_GENERATIONAL)
      return sGcMode==gcmFull;
      #else
      return true;
      #endif
   }

   void repoolReclaimedBlock(BlockDataInfo *block)
   {
      // The mMaxHoleSize has changed - possibly return to one of the pools
   }


   #ifdef HXCPP_GC_CONCURRENT
   // Heap bound: the size the block heap may reach now (the goal less the
   //  large objects, plus a slack while a cycle is running)
   size_t HeapBlockLimit()
   {
      size_t goal = sgHeapGoal;
      size_t large = mLargeAllocated;
      size_t limit = goal>large ? goal-large : 0;
      if (sgConcurrentCycleActive)
         limit += std::max(goal/4, (size_t)16*1024*1024);
      return limit;
   }

   // The quick-start test of Collect: old-generation pressure calls for a
   //  cycle at the next collect
   bool ConcurrentCycleDue()
   {
      if (mAllBlocksCount<=0)
         return false;
      double filled = (double)mRowsInUse/(double)(mAllBlocksCount*IMMIX_USEFUL_LINES);
      double projected = filled + (1.0-filled)*mGenerationalRetainEstimate;
      return projected >= sgConcurrentTriggerRatio-0.1;
   }

   // Room left for new objects before the next collect: the unclaimed free
   //  lines of the free list, plus the growth allowed
   size_t ConcurrentRoomLeft()
   {
      int lines = sgFreeListLines - sgFreeListClaimedLines;
      size_t room = lines>0 ? ((size_t)lines)<<IMMIX_LINE_BITS : 0;
      size_t working = GetWorkingMemory();
      size_t limit = std::min((size_t)sgConcurrentGrowthCap, (size_t)sWorkingMemorySize);
      if (sgHeapGoal && limit>HeapBlockLimit())
         limit = HeapBlockLimit();
      if (limit>working)
         room += limit-working;
      return room;
   }
   #endif

   BlockDataInfo *GetFreeBlock(int inRequiredBytes, hx::ImmixAllocator *inAlloc)
   {
      #ifdef HXCPP_GC_CONCURRENT
      // Near the heap goal, start a due cycle while the free list still
      //  holds what the cycle is expected to allocate: started on an empty
      //  free list (the quick-start inside a collect), the whole cycle would
      //  allocate into new blocks, which the goal no longer allows. Below
      //  the goal the heap grows during cycles as before. Tested once per
      //  collect.
      if (sgEarlyStartArmed && sgHeapGoal && !sgConcurrentCycleActive && sgInternalEnable &&
            !hx::gPauseForCollect && GetWorkingMemory() + sgCycleReserve >= HeapBlockLimit() &&
            ConcurrentRoomLeft() <= sgCycleReserve)
      {
         sgEarlyStartArmed = false;
         if (ConcurrentCycleDue())
         {
            #ifndef HXCPP_SINGLE_THREADED_APP
            hx::EnterGCFreeZone();
            gThreadStateChangeLock->lock();
            hx::ExitGCFreeZoneLocked();
            #endif
            if (!sgConcurrentCycleActive)
               inAlloc->SetupStackAndCollect(false,false,true,false);
            #ifndef HXCPP_SINGLE_THREADED_APP
            gThreadStateChangeLock->unlock();
            #endif
         }
      }
      #endif

      while(true)
      {
         BlockDataInfo *result = GetNextFree(inRequiredBytes);
         if (result)
         {
            result->zeroAndUnlock();

            // After zero/reclaim, it might be that the hole size is smaller than we thought.
            if (result->mMaxHoleSize>=inRequiredBytes)
               return result;

            repoolReclaimedBlock(result);
            continue;
         }

         if (hx::gPauseForCollect)
         {
            hx::PauseForCollect();
            continue;
         }

         #ifndef HXCPP_SINGLE_THREADED_APP
         hx::EnterGCFreeZone();
         gThreadStateChangeLock->lock();
         hx::ExitGCFreeZoneLocked();

         result = GetNextFree(inRequiredBytes);
         #endif

         bool forceCompact = false;
         bool growthOk = !sgInternalEnable || GetWorkingMemory()<sWorkingMemorySize;
         #ifdef HXCPP_GC_CONCURRENT
         bool atLimit = sgHeapGoal && GetWorkingMemory() >= HeapBlockLimit();
         if (!growthOk && sgConcurrentCycleActive && !atLimit)
         {
            // Borrow memory rather than stalling this thread until the
            //  concurrent cycle completes - but ask it to hurry up
            sgConcurrentAccelerate = true;
            growthOk = true;
         }
         if (atLimit)
         {
            // Heap bound: the collect below waits for the running cycle (or
            //  runs a minor) instead of growing the heap
            growthOk = false;
            if (sgConcurrentCycleActive)
            {
               sgConcurrentAccelerate = true;
               sgHeapLimitWaits++;
            }
         }
         #endif
         if (!result && allowMoreBlocks() && growthOk)
         {
            if (AllocMoreBlocks(forceCompact,false))
               result = GetNextFree(inRequiredBytes);
         }

         if (!result)
         {
            #ifdef HXCPP_GC_CONCURRENT
            if (sgConcurrentVerbose && forceCompact)
               GCLOG("Concurrent GC: first-collect already compact (growth failed)\n");
            #endif
            inAlloc->SetupStackAndCollect(false,forceCompact,true,true);
            result = GetNextFree(inRequiredBytes);
         }

         #ifdef HXCPP_GC_CONCURRENT
         if (!result && sgHeapGoal && sgConcurrentCycleActive && GetWorkingMemory() >= HeapBlockLimit())
         {
            // Heap bound: the collect above started a cycle (quick-start)
            //  on an empty free list; wait for it rather than grow
            sgHeapLimitWaits++;
            inAlloc->SetupStackAndCollect(false,false,true,true);
            result = GetNextFree(inRequiredBytes);
         }
         if (!result)
         {
            // Prefer growing the heap (the concurrent collector will reclaim
            //  it) over a stop-the-world compaction
            bool dummyCompact = false;
            if (AllocMoreBlocks(dummyCompact,false))
               result = GetNextFree(inRequiredBytes);
         }
         #endif

         if (!result && !forceCompact)
         {
            // Try with compact this time...
            #ifdef HXCPP_GC_CONCURRENT
            if (sgConcurrentVerbose)
               GCLOG("Concurrent GC: escalating to compact (req=%d, working=%dk, cap=%dk, cycle=%d)\n",
                     inRequiredBytes, (int)(GetWorkingMemory()>>10), (int)(sgConcurrentGrowthCap>>10), (int)sgConcurrentCycleActive);
            #endif
            forceCompact = true;
            inAlloc->SetupStackAndCollect(false,forceCompact,true,true);
            result = GetNextFree(inRequiredBytes);
         }

         if (!result)
         {
            if (AllocMoreBlocks(forceCompact,false))
               result = GetNextFree(inRequiredBytes);
         }

         if (!result)
         {
            GCLOG("Memory exhausted.\n");
            #ifndef HXCPP_M64
            GCLOG(" try 64 bit build.\n");
            #endif
            #ifndef HXCPP_GC_BIG_BLOCKS
            GCLOG(" try HXCPP_GC_BIG_BLOCKS.\n");
            #endif
            DebuggerTrap();
         }

         // Assume all wil be used
         mCurrentRowsInUse += result->GetFreeRows();

         #ifndef HXCPP_SINGLE_THREADED_APP
         gThreadStateChangeLock->unlock();
         #endif


         result->zeroAndUnlock();

         // After zero/reclaim, it might be that the hole size is smaller than we thought.
         if (result->mMaxHoleSize>=inRequiredBytes)
            return result;

         repoolReclaimedBlock(result);
      }
  }

   #if  defined(HXCPP_VISIT_ALLOCS) // {

  void MoveSpecial(hx::Object *inTo, hx::Object *inFrom, int size)
   {
      #ifdef HX_WATCH
      if (hxInWatchList(inFrom))
         GCLOG("****** watch MOVE from %p\n",inFrom);
      if (hxInWatchList(inTo))
         GCLOG("****** watch MOVE to %p\n",inTo);
      #endif
       // FinalizerList will get visited...

       hx::FinalizerMap::iterator i = hx::sFinalizerMap.find(inFrom);
       if (i!=hx::sFinalizerMap.end())
       {
          hx::finalizer f = i->second;
          hx::sFinalizerMap.erase(i);
          hx::sFinalizerMap[inTo] = f;
       }

       hx::HaxeFinalizerMap::iterator h = hx::sHaxeFinalizerMap.find(inFrom);
       if (h!=hx::sHaxeFinalizerMap.end())
       {
          hx::HaxeFinalizer f = h->second;
          hx::sHaxeFinalizerMap.erase(h);
          hx::sHaxeFinalizerMap[inTo] = f;
       }

       hx::MakeZombieSet::iterator mz = hx::sMakeZombieSet.find(inFrom);
       if (mz!=hx::sMakeZombieSet.end())
       {
          hx::sMakeZombieSet.erase(mz);
          hx::sMakeZombieSet.insert(inTo);
       }

       hx::ObjectIdMap::iterator id = hx::sObjectIdMap.find(inFrom);
       if (id!=hx::sObjectIdMap.end())
       {
          hx::sIdObjectMap[id->second] = inTo;
          hx::sObjectIdMap[inTo] = id->second;
          hx::sObjectIdMap.erase(id);
       }

       // Maybe do something faster with weakmaps

#ifdef HXCPP_TELEMETRY
       //printf(" -- moving %018x to %018x, size %d\n", inFrom, inTo, size);
       __hxt_gc_realloc(inFrom, inTo, size);
#endif

   }



   bool MoveBlocks(MoveBlockJob &inJob,BlockDataStats &ioStats)
   {
      BlockData *dest = 0;
      BlockDataInfo *destInfo = 0;
      unsigned int *destStarts = 0;
      int hole = -1;
      int holes = 0;
      int destPos = 0;
      int destLen = 0;

      int moveObjs = 0;
      int clearedBlocks = 0;

      while(true)
      {
         BlockDataInfo *from = inJob.getFrom();
         if (!from)
            break;
         if (from->calcFragScore()>FRAG_THRESH)
            ioStats.fraggedBlocks--;
         ioStats.rowsInUse -= from->mUsedRows;
         if (!from->isEmpty())
            ioStats.emptyBlocks ++;

         unsigned int *allocStart = from->allocStart;
         #ifdef SHOW_MEM_EVENTS
         //GCLOG("Move from %p (%d x %d)\n", from, from->mUsedRows, from->mHoles );
         #endif

         const unsigned char *rowMarked = from->mPtr->mRowMarked;
         for(int r=IMMIX_HEADER_LINES;r<IMMIX_LINES;r++)
         {
            if (rowMarked[r])
            {
               unsigned int starts = allocStart[r];
               if (!starts)
                  continue;
               for(int i=0;i<32;i++)
               {
                  if ( starts & (1<<i))
                  {
                     unsigned int *row = (unsigned int *)from->mPtr->mRow[r];
                     unsigned int &header = row[i];

                     if ((header&IMMIX_ALLOC_MARK_ID) == hx::gMarkID)
                     {
                        int size = ((header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT);
                        int allocSize = size + sizeof(int);

                        while(allocSize + ALIGN_PADDING(destPos)>destLen)
                        {
                           hole++;
                           if (hole<holes)
                           {
                              destPos = destInfo->mRanges[hole].start;
                              destLen = destInfo->mRanges[hole].length;
                           }
                           else
                           {
                              if (destInfo)
                                 destInfo->makeFull();
                              do
                              {
                                 destInfo = inJob.getTo();
                                 if (!destInfo)
                                    goto all_done;
                              } while(destInfo->mHoles==0);


                              ioStats.rowsInUse += IMMIX_USEFUL_LINES - destInfo->mUsedRows;
                              //destInfo->zero();
                              dest = destInfo->mPtr;
                              destStarts = destInfo->allocStart;

                              hole = 0;
                              holes = destInfo->mHoles;
                              destPos = destInfo->mRanges[hole].start;
                              destLen = destInfo->mRanges[hole].length;
                           }
                        }

                        #ifdef HXCPP_ALIGN_ALLOC
                        destPos += ALIGN_PADDING(destPos);
                        #endif

                        int startRow = destPos>>IMMIX_LINE_BITS;

                        destStarts[ startRow ] |= hx::gImmixStartFlag[destPos&127];

                        unsigned int *buffer = (unsigned int *)((char *)dest + destPos);

                        unsigned int headerPreserve = header & IMMIX_HEADER_PRESERVE;

                        int end = destPos + allocSize;

                        *buffer++ =  (( (end+(IMMIX_LINE_LEN-1))>>IMMIX_LINE_BITS) -startRow) |
                                        (size<<IMMIX_ALLOC_SIZE_SHIFT) |
                                        headerPreserve |
                                        hx::gMarkID;
                        destPos = end;
                        destLen -= allocSize;

                        unsigned int *src = row + i + 1;

                        MoveSpecial((hx::Object *)buffer,(hx::Object *)src, size);

                        // Result has moved - store movement in original position...
                        memcpy(buffer, src, size);
                        //GCLOG("   move %p -> %p %d (%08x %08x )\n", src, buffer, size, buffer[-1], buffer[1] );

                        *(unsigned int **)src = buffer;
                        header = IMMIX_OBJECT_HAS_MOVED;
                        moveObjs++;

                        starts &= ~(1<<i);
                        if (!starts)
                           break;
                     }
                  }
               }
            }
         }

         all_done:
         if (destInfo)
         {
            // Still have space, which means from finished.
            destInfo->makeFull();
            from->clear();
            clearedBlocks++;
            // Could remove some used rows from stats
         }
         else
         {
            // Partialy cleared, then ran out of to blocks - remove from allocation this round
            if (from)
            {
               // Could maybe be a bit smarter here
               ioStats.rowsInUse += from->mUsedRows;
               from->makeFull();
            }
         }
      }

      #ifdef SHOW_FRAGMENTATION
      GCLOG("Moved %d objects (%d/%d blocks)\n", moveObjs, clearedBlocks, mAllBlocks.size());
      #endif

      if (moveObjs)
      {
         AdjustPointers(0);
      }


      return moveObjs;
   }

   void AdjustPointers(hx::QuickVec<hx::Object *> *inRemembered)
   {
      class AdjustPointer : public hx::VisitContext
      {
         GlobalAllocator *mAlloc;
      public:
         AdjustPointer(GlobalAllocator *inAlloc) : mAlloc(inAlloc) {  }
      
         void visitObject(hx::Object **ioPtr) HXCPP_OVERRIDE
         {
            if ( ((*(unsigned int **)ioPtr)[-1]) == IMMIX_OBJECT_HAS_MOVED )
            {
               //GCLOG("  patch object to  %p -> %p\n", *ioPtr,  (*(hx::Object ***)ioPtr)[0]);
               *ioPtr = (*(hx::Object ***)ioPtr)[0];
               //GCLOG("    %08x %08x ...\n", ((int *)(*ioPtr))[0], ((int *)(*ioPtr))[1] ); 
            }
         }

         void visitAlloc(void **ioPtr) HXCPP_OVERRIDE
         {
            if ( ((*(unsigned int **)ioPtr)[-1]) == IMMIX_OBJECT_HAS_MOVED )
            {
               //GCLOG("  patch reference to  %p -> %p\n", *ioPtr,  (*(void ***)ioPtr)[0]);
               *ioPtr = (*(void ***)ioPtr)[0];
               //GCLOG("    %08x %08x ...\n", ((int *)(*ioPtr))[0], ((int *)(*ioPtr))[1] ); 
            }
         }
      };


      AdjustPointer adjust(this);
      VisitAll(&adjust,true, inRemembered);
   }


   #ifdef HXCPP_GC_GENERATIONAL
   BlockDataInfo *getNextBlockWithoutSurvivors(int &ioPosition)
   {
      while(ioPosition<mAllBlocks.size())
      {
         BlockDataInfo *b = mAllBlocks[ioPosition++];
         if (b->mHoles>0 && !b->mHasSurvivor)
            return b;
      }
      return 0;
   }

 

   int MoveSurvivors(hx::QuickVec<hx::Object *> *inRemembered)
   {
      int sourceScan = 0;
      int destScan = 0;
      int moveObjs = 0;
      int clearedBlocks = 0;

      BlockDataInfo *destInfo = 0;
      BlockData *dest = 0;
      int destHole = 0;
      int destPos = 0;
      int destLen = 0;
      unsigned int *destStarts = 0;

      BlockDataInfo *from = 0;

      int tested = 0;

      int all = mAllBlocks.size();
      for(int srcBlock=0; srcBlock<all; srcBlock++)
      {
         from = mAllBlocks[srcBlock];
         if (from->mPinned || !from->mHasSurvivor)
         {
            from = 0;
            continue;
         }
         tested++;
         unsigned int *srcStart = from->allocStart;

         // Scan nursery for survivors
         for(int hole = 0; hole<from->mHoles; hole++)
         {
            int start = from->mRanges[hole].start;
            int len = from->mRanges[hole].length;
            int startRow = start >> IMMIX_LINE_BITS;
            int end = startRow + (len >> IMMIX_LINE_BITS);
            for(int r = startRow; r<end;r++)
            {
               unsigned int &startFlags = srcStart[r];
               if (startFlags)
               {
                  for(int loc=0;loc<32;loc++)
                     if (startFlags & (1<<loc))
                     {
                        unsigned int *row = (unsigned int *)from->mPtr->mRow[r];
                        unsigned int &header = row[loc];

                        if ((header&IMMIX_ALLOC_MARK_ID) == hx::gMarkID)
                        {
                           int size = ((header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT);
                           int allocSize = size + sizeof(int);

                           // Find dest reqion ...
                           while(destHole==0 || destLen < ALIGN_PADDING(destPos) + allocSize)
                           {
                              if (destHole==0)
                              {
                                 if (destInfo)
                                    destInfo->makeFull();
                                 destInfo = getNextBlockWithoutSurvivors(destScan);
                                 if (!destInfo)
                                    goto no_more_moves;

                                 destHole = -1;
                                 destLen = 0;
                              }
                              if (destLen + ALIGN_PADDING(0)<allocSize)
                              {
                                 destHole++;
                                 if (destHole>=destInfo->mHoles)
                                    destHole = 0;
                                 else
                                 {
                                    dest = destInfo->mPtr;
                                    destPos = destInfo->mRanges[destHole].start;
                                    destLen = destInfo->mRanges[destHole].length;
                                    destStarts = destInfo->allocStart;
                                 }
                              }
                           }

                           // TODO - not copy + paste

                        printf("Move!\n");
                           #ifdef HXCPP_ALIGN_ALLOC
                           destPos += ALIGN_PADDING(destPos);
                           #endif

                           int startRow = destPos>>IMMIX_LINE_BITS;

                           destStarts[ startRow ] |= hx::gImmixStartFlag[destPos&127];

                           unsigned int *buffer = (unsigned int *)((char *)dest + destPos);

                           unsigned int headerPreserve = header & IMMIX_HEADER_PRESERVE;

                           int end = destPos + allocSize;

                           *buffer++ =  (( (end+(IMMIX_LINE_LEN-1))>>IMMIX_LINE_BITS) -startRow) |
                                           (size<<IMMIX_ALLOC_SIZE_SHIFT) |
                                           headerPreserve |
                                           hx::gMarkID;
                           destPos = end;
                           destLen -= allocSize;

                           unsigned int *src = row + loc + 1;

                           MoveSpecial((hx::Object *)buffer,(hx::Object *)src, size);

                           // Result has moved - store movement in original position...
                           memcpy(buffer, src, size);
                           //GCLOG("   move %p -> %p %d (%08x %08x )\n", src, buffer, size, buffer[-1], buffer[1] );

                           *(unsigned int **)src = buffer;
                           header = IMMIX_OBJECT_HAS_MOVED;
                           moveObjs++;

                           startFlags &= ~(1<<loc);
                           if (!startFlags)
                              break;
                        }
                     }
               }
            }
         }

         no_more_moves:
            if (destInfo)
            {
               destInfo->makeFull();
               clearedBlocks++;
            }
            else
            {
               // Partialy cleared, then ran out of to blocks - remove from allocation this round
               if (from && moveObjs)
               {
                  // Could maybe be a bit smarter here
                  //ioStats.rowsInUse += from->mUsedRows;
                  from->makeFull();
               }
            }
      }

      #ifdef SHOW_FRAGMENTATION
      //GCLOG("Compacted nursery %d objects (%d/%d blocks)\n", moveObjs, clearedBlocks, mAllBlocks.size());
      #endif

      if (moveObjs)
      {
         AdjustPointers(inRemembered);
      }

      return moveObjs;
   }
   #endif

   #ifdef HXCPP_GC_CONCURRENT
   // Heap bound, in the publish pause (marking and sweep done, the world
   //  stopped): frees the block groups whose blocks are all empty and not
   //  owned by an allocator, until the block heap is down to inTarget bytes.
   //  The free list is rebuilt right after. Returns the blocks released.
   size_t ReleaseEmptyGroupsAbove(size_t inTarget)
   {
      size_t working = GetWorkingMemory();
      if (working<=inTarget)
         return 0;
      for(int i=0;i<gAllocGroups.size();i++)
         gAllocGroups[i].isEmpty = gAllocGroups[i].alloc!=0;
      for(int i=0;i<mAllBlocks.size();i++)
      {
         BlockDataInfo *info = mAllBlocks[i];
         if (!info->isEmpty() || info->mOwned || info->mPinned || info->mZeroLock)
            gAllocGroups[info->mGroupId].isEmpty = false;
      }
      bool any = false;
      for(int i=0;i<gAllocGroups.size();i++)
         gAllocGroups[i].release = false;
      // Highest groups first
      for(int i=gAllocGroups.size()-1;i>=0 && working>inTarget;i--)
      {
         GroupInfo &g = gAllocGroups[i];
         if (g.alloc && g.isEmpty && g.blocks>0)
         {
            g.release = true;
            working -= (size_t)g.blocks<<IMMIX_BLOCK_BITS;
            any = true;
         }
      }
      if (!any)
         return 0;
      size_t released = 0;
      for(int i=0; i<mAllBlocks.size(); )
      {
         GroupInfo &g = gAllocGroups[mAllBlocks[i]->mGroupId];
         if (g.alloc && g.release)
         {
            mAllBlocks[i]->destroy();
            mAllBlocks.erase(i);
            released++;
         }
         else
            i++;
      }
      for(int i=0;i<gAllocGroups.size();i++)
      {
         GroupInfo &g = gAllocGroups[i];
         if (g.alloc && g.release)
         {
            HxFreeGCBlock(g.alloc);
            g.alloc = 0;
         }
         g.release = false;
      }
      mAllBlocksCount = mAllBlocks.size();
      sgHeapReleasedBytes += released<<IMMIX_BLOCK_BITS;
      return released;
   }
   #endif

   int releaseEmptyGroups(BlockDataStats &outStats, size_t releaseSize)
   {
      int released=0;
      int groups=0;
      for(int i=0; i<mAllBlocks.size(); i++ )
      {
         if (!mAllBlocks[i]->isEmpty())
             gAllocGroups[mAllBlocks[i]->mGroupId].isEmpty=false;
      }

      #ifdef HXCPP_GC_VERIFY
      typedef std::pair< void *, void * > ReleasedRange;
      std::vector<ReleasedRange> releasedRange;
      std::vector<int> releasedGids;
      #endif

      for(int i=0;i<gAllocGroups.size();i++)
      {
         GroupInfo &g = gAllocGroups[i];
         if (g.alloc && g.isEmpty && !g.pinned)
         {
            size_t groupBytes = g.blocks << (IMMIX_BLOCK_BITS);

            #ifdef SHOW_MEM_EVENTS_VERBOSE
            GCLOG("Release group %d: %p -> %p\n", i, g.alloc, g.alloc+groupBytes);
            #endif
            #ifdef HXCPP_GC_VERIFY
            releasedRange.push_back( ReleasedRange(g.alloc, g.alloc+groupBytes) );
            releasedGids.push_back(i);
            #endif

            HxFreeGCBlock(g.alloc);
            g.alloc = 0;

            groups++;

            if (groupBytes > releaseSize)
               break;

            releaseSize -= groupBytes;
         }
      }

      // Release blocks
      for(int i=0; i<mAllBlocks.size();  )
      {
         if (!gAllocGroups[mAllBlocks[i]->mGroupId].alloc)
         {
            outStats.emptyBlocks--;
            released++;
            mAllBlocks[i]->destroy();
            mAllBlocks.erase(i);
         }
         else
         {
            #ifdef HXCPP_GC_VERIFY
            for(int g=0;g<releasedGids.size();g++)
               if (mAllBlocks[i]->mGroupId == releasedGids[g])
               {
                  printf("Group %d should be released.\n", mAllBlocks[i]->mGroupId);
                  DebuggerTrap();
               }
            #endif
            i++;
         }
      }

      #ifdef HXCPP_GC_VERIFY
      for(int i=0;i<mAllBlocks.size();i++)
      {
         BlockDataInfo *info = mAllBlocks[i];
         void *ptr = info->mPtr;
         for(int r=0;r<releasedRange.size();r++)
         if ( ptr>=releasedRange[r].first && ptr<releasedRange[r].second )
         {
            printf("Released block %p(%d:%p) still in list\n", info, info->mId, info->mPtr );
            DebuggerTrap();
         }
      }

      VerifyBlockOrder();
      #endif


      #if defined(SHOW_MEM_EVENTS) || defined(SHOW_FRAGMENTATION)
      GCLOG("Release %d blocks, %d groups,  %s\n", released, groups, formatBytes((size_t)released<<(IMMIX_BLOCK_BITS)).c_str());
      #endif
      return released;
   }


   void calcMoveOrder()
   {
      for(int i=0;i<gAllocGroups.size();i++)
         gAllocGroups[i].clear();

      for(int i=0; i<mAllBlocks.size(); i++ )
      {
         BlockDataInfo &block = *mAllBlocks[i];
         GroupInfo &g = gAllocGroups[block.mGroupId];
         if (block.mPinned)
            g.pinned = true;
         g.usedBytes += block.mUsedBytes;
         g.usedSpace += block.mUsedRows<<IMMIX_LINE_BITS;
      }

      for(int i=0; i<mAllBlocks.size(); i++ )
      {
         BlockDataInfo &block = *mAllBlocks[i];
         GroupInfo &g = gAllocGroups[block.mGroupId];
         // Base on group wasted space (when not pinned)
         block.mMoveScore = g.getMoveScore();
      }
   }

   #endif // } defined(HXCPP_VISIT_ALLOCS)
 
   void *GetIDObject(int inIndex)
   {
      std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
      if (inIndex<0 || inIndex>hx::sIdObjectMap.size())
         return 0;
      return hx::sIdObjectMap[inIndex];
   }

   int GetObjectID(void * inPtr)
   {
      std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
      hx::ObjectIdMap::iterator i = hx::sObjectIdMap.find( (hx::Object *)inPtr );
      if (i!=hx::sObjectIdMap.end())
         return i->second;

      int id = 0;
      if (hx::sFreeObjectIds.size()>0)
      {
         id = hx::sFreeObjectIds.pop();
      }
      else
      {
         id = hx::sObjectIdMap.size();
         hx::sIdObjectMap.push(0);
      }
      hx::sObjectIdMap[(hx::Object *)inPtr] = id;
      hx::sIdObjectMap[id] = (hx::Object *)inPtr;
      return id;
   }


   void ClearRowMarks()
   {
      for(int i=0;i<mAllBlocks.size();i++)
         mAllBlocks[i]->clearRowMarks();
   }


   void ClearBlockMarks()
   {
      for(int i=0;i<mAllBlocks.size();i++)
         mAllBlocks[i]->clearBlockMarks();
   }

   #ifdef HXCPP_VISIT_ALLOCS
   void VisitAll(hx::VisitContext *inCtx,bool inMultithread = false,hx::QuickVec<hx::Object *> *inRemembered = 0)
   {
      if (inRemembered)
      {
         int n = inRemembered->size();
         for(int i=0;i<n;i++)
            (*inRemembered)[i]->__Visit(inCtx);
      }
      else if (MAX_GC_THREADS>1 && inMultithread && mAllBlocks.size())
      {
         sThreadVisitContext = inCtx;
         StartThreadJobs(tpjVisitBlocks, mAllBlocks.size(), true);
         sThreadVisitContext = 0;
      }
      else
         for(int i=0;i<mAllBlocks.size();i++)
            mAllBlocks[i]->VisitBlock(inCtx);

      for(int i=0;i<mLocalAllocs.size();i++)
         VisitLocalAlloc(mLocalAllocs[i], inCtx);

      hx::VisitClassStatics(inCtx);

      for(hx::RootSet::iterator i = hx::sgRootSet.begin(); i!=hx::sgRootSet.end(); ++i)
      {
         hx::Object **obj = *i;
         if (*obj)
            inCtx->visitObject(obj);
      }


      if (hx::sgOffsetRootSet)
         for(hx::OffsetRootSet::iterator i = hx::sgOffsetRootSet->begin(); i!=hx::sgOffsetRootSet->end(); ++i)
         {
            char *ptr = *(char **)(i->first);
            int offset = i->second;
            hx::Object *obj = (hx::Object *)(ptr - offset);

            if (obj)
            {
               hx::Object *obj0 = obj;
               inCtx->visitObject(&obj);
               if (obj!=obj0)
                  *(char **)(i->first) = (char *)(obj) + offset;
            }
         }

      if (hx::sgFinalizers)
         for(int i=0;i<hx::sgFinalizers->size();i++)
            (*hx::sgFinalizers)[i]->Visit(inCtx);

      for(int i=0;i<hx::sFinalizableList.size();i++)
         inCtx->visitAlloc( &hx::sFinalizableList[i].base );

      for(int i=0;i<hx::sZombieList.size();i++)
         inCtx->visitObject( &hx::sZombieList[i] );

      for(int i=0;i<hx::sWeakRefs.size(); i++)
         inCtx->visitObject( (hx::Object **) &hx::sWeakRefs[i] );

      for(int i=0;i<hx::sWeakHashList.size();i++)
         inCtx->visitObject( (hx::Object **) &hx::sWeakHashList[i] );

   }

   #endif

   void ReclaimAsync(BlockDataStats &outStats)
   {
      while(!sgThreadPoolAbort)
      {
         int blockId = _hx_atomic_add(&mThreadJobId, 1);
         if (blockId>=mAllBlocks.size())
            break;

         if ( sgThreadPoolJob==tpjReclaimFull)
            mAllBlocks[blockId]->reclaim<true>(&outStats);
         else
            mAllBlocks[blockId]->reclaim<false>(&outStats);
      }
   }

   void CountAsync(BlockDataStats &outStats)
   {
      // Blocks are claimed in batches: one atomic add per block on the
      //  shared cursor costs more than counting the block when several
      //  threads contend for its cache line
      enum { BATCH = 16 };
      int n = mAllBlocks.size();
      while(!sgThreadPoolAbort)
      {
         int first = _hx_atomic_add(&mThreadJobId, BATCH);
         if (first>=n)
            break;
         int last = std::min(first+BATCH, n);
         for(int b=first;b<last;b++)
            mAllBlocks[b]->countRows(outStats);
      }
   }


   void GetStatsAsync(BlockDataStats &outStats)
   {
      while(!sgThreadPoolAbort)
      {
         int blockId = _hx_atomic_add(&mThreadJobId, 1);
         if (blockId>=mAllBlocks.size())
            break;

         mAllBlocks[blockId]->getStats( outStats );
      }
   }

  

   #ifdef HXCPP_VISIT_ALLOCS
   void VisitBlockAsync(hx::VisitContext *inCtx)
   {
      while(!sgThreadPoolAbort)
      {
         int blockId = _hx_atomic_add(&mThreadJobId, 1);
         if (blockId>=mAllBlocks.size())
            break;

         mAllBlocks[blockId]->VisitBlock(inCtx);
      }
   }
   #endif


   void ZeroAsync()
   {
      while(!sgThreadPoolAbort)
      {
         int zeroListId = _hx_atomic_add(&mThreadJobId, 1);
         if (zeroListId>=mZeroList.size())
            break;

         BlockDataInfo *info = mZeroList[zeroListId];
         info->tryZero();
      }
   }

   bool ZeroAsyncJit()
   {
      int spinCount = 0;
      while(!sgThreadPoolAbort)
      {
         if (mZeroListQueue>=sMaxZeroQueueSize)
         {
            spinCount++;
            if (spinCount<10000)
               // Spin
               continue;
            // Full for now, so sleep...
            return true;
         }
         spinCount = 0;

         // Look at next block...
         int zeroListId = _hx_atomic_add(&mThreadJobId, 1);
         if (zeroListId>=mZeroList.size())
         {
            // Done, so sleep...
            return true;
         }

         BlockDataInfo *info = mZeroList[zeroListId];
         if (info->tryZero())
         {
            // We zeroed it, so increase queue count
            _hx_atomic_add(&mZeroListQueue, 1);
            #ifdef PROFILE_THREAD_USAGE
            sThreadBlockZeroCount++;
            #endif
         }
      }

      return true;
   }

   // Try to maintain between sMinZeroQueueSize and sMaxZeroQueueSize pre-zeroed blocks
   void onZeroedBlockDequeued()
   {
      // Wake the thread?
      if (_hx_atomic_sub(&mZeroListQueue, 1)<sMinZeroQueueSize && !sRunningThreads)
      {
         if (mZeroListQueue + mThreadJobId < mZeroList.size())
         {
            // Wake zeroing thread
            std::lock_guard<std::mutex> l(sThreadPoolLock);
            if (!(sRunningThreads & 0x01))
            {
               #ifdef PROFILE_THREAD_USAGE
               sThreadZeroPokes++;
               #endif
               wakeThreadLocked(0);
            }
         }
      }
   }


   void finishThreadJob(int inId)
   {
      std::lock_guard<std::mutex> l(sThreadPoolLock);
      if (sRunningThreads & (1<<inId))
      {
         sRunningThreads &= ~(1<<inId);
         sLazyThreads = sRunningThreads != sAllThreads;

         if (!sRunningThreads)
            SignalThreadPool(sThreadJobDone,sThreadJobDoneSleeping);
      }
      else
      {
         printf("Finishe non-runnning thread?\n");
         DebuggerTrap();
      }
   }

   void waitForThreadWake(int inId)
   {
        std::lock_guard<std::mutex> l(sThreadPoolLock);
        int count = 0;

        // May be woken multiple times if sRunningThreads is set to 0 then 1 before we sleep
        sThreadSleeping[inId] = true;
        // Spurious wake?
        sThreadWake[inId]->wait(sThreadPoolLock, [&inId]() { return sRunningThreads & (1 << inId); });
        
        sThreadSleeping[inId] = false;
   }


   #ifdef HXCPP_GC_CONCURRENT
   static inline void ClearRememberedChunk(hx::MarkChunk *c)
   {
      int count = c->count;
      for(int i=0;i<count;i++)
         ((unsigned char *)c->stack[i])[HX_ENDIAN_MARK_ID_BYTE] &= ~HX_GC_REMEMBERED;
   }

   void ClearRememberedAsync()
   {
      // Chunks are claimed with an atomic cursor; every object's mark byte
      //  appears at most once (the remembered bit dedups at enqueue), so the
      //  byte writes are disjoint and need no further synchronisation.
      int count = (int)sgClearRememberedChunks.size();
      while(true)
      {
         int idx = _hx_atomic_add(&sgClearRememberedIndex, 1);
         if (idx >= count)
            break;
         ClearRememberedChunk(sgClearRememberedChunks[idx]);
      }
   }
   #endif // HXCPP_GC_CONCURRENT

   void ThreadLoop(int inId)
   {
      #ifdef __APPLE__
      // Without an explicit QoS the pool threads are scheduled on the
      //  efficiency cores, which defeats parallel pause work (the world is
      //  stopped, the performance cores are idle precisely then)
      pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
      #endif

      hx::MarkContext context(inId);

      #ifdef HXCPP_TRACY
      char threadName[32];
      snprintf(threadName,sizeof(threadName),"hxcpp gc worker %d",inId);
      HX_GC_TRACY_THREAD(threadName);
      #endif

      while(true)
      {
         waitForThreadWake(inId);

         #ifdef HXCPP_GC_VERIFY
         if (! (sRunningThreads & (1<<inId)) )
            printf("Bad running threads!\n");
         #endif

         if (sgThreadPoolJob==tpjMark)
         {
            HX_GC_TRACY_ZONE_CONCURRENT("GC mark");
            context.processMarkStack();
         }
         else if (sgThreadPoolJob==tpjAsyncZeroJit)
         {
            #ifdef PROFILE_THREAD_USAGE
            sThreadZeroWaits++;
            #endif
            if (ZeroAsyncJit())
               finishThreadJob(inId);
         }
         else
         {
            if (sgThreadPoolJob==tpjReclaimFull || sgThreadPoolJob==tpjReclaim)
               ReclaimAsync(sThreadBlockDataStats[inId]);

            else if (sgThreadPoolJob==tpjCountRows)
               CountAsync(sThreadBlockDataStats[inId]);

            else if (sgThreadPoolJob==tpjGetStats)
               GetStatsAsync(sThreadBlockDataStats[inId]);

            #ifdef HXCPP_VISIT_ALLOCS
            else if (sgThreadPoolJob==tpjVisitBlocks)
               VisitBlockAsync(sThreadVisitContext);
            #endif

            else if (sgThreadPoolJob==tpjAsyncZero)
               ZeroAsync();

            #ifdef HXCPP_GC_CONCURRENT
            else if (sgThreadPoolJob==tpjClearRemembered)
               ClearRememberedAsync();
            #endif

            finishThreadJob(inId);
         }
      }
   }

   static void SThreadLoop( void *inInfo )
   {
      sGlobalAlloc->ThreadLoop((int)(size_t)inInfo);
   }

   void CreateWorker(int inId)
   {
      void *info = (void *)(size_t)inId;

      #if defined(__EMSCRIPTEN__)
         // Only one thread
      #else
         sThreadWake[inId] = new std::condition_variable_any();
         if (0 == inId)
         {
             sThreadJobDone = new std::condition_variable_any();
         }

         sThreadSleeping[inId] = false;

         std::thread thread(SThreadLoop, info);

         thread.detach();
      #endif
   }

   void StopThreadJobs(bool inKill)
   {
      bool maybeExtraWake = false;

      if (sAllThreads)
      {
         if (inKill)
         {
            sgThreadPoolAbort = true;
            if (sgThreadPoolJob==tpjAsyncZeroJit)
            {
               std::lock_guard<std::mutex> l(sThreadPoolLock);
               // Thread will be waiting, but not finished
               if (sRunningThreads & 0x1)
               {
                  sgThreadPoolJob = tpjNone;
                  maybeExtraWake = true;
                  wakeThreadLocked(0);
               }
            }
         }


         std::lock_guard<std::mutex> l(sThreadPoolLock);
         sThreadJobDoneSleeping = true;
         sThreadJobDone->wait(sThreadPoolLock, []() { return sRunningThreads == false; });
         sThreadJobDoneSleeping = false;
         sgThreadPoolAbort = false;
         sAllThreads = 0;
         sgThreadPoolJob = tpjNone;
         sLazyThreads = 0;
      }
   }


   // Waits for the jobs started with StartThreadJobs(..., inWait=false) by
   //  the calling thread, after it has done its own share of the work
   void JoinThreadJobs()
   {
      std::lock_guard<std::mutex> l(sThreadPoolLock);
      sThreadJobDoneSleeping = true;
      sThreadJobDone->wait(sThreadPoolLock, []() { return sRunningThreads == false; });
      sThreadJobDoneSleeping = false;

      sAllThreads = 0;
      sgThreadPoolJob = tpjNone;
      sLazyThreads = 0;
   }

   void StartThreadJobs(ThreadPoolJob inJob, int inWorkers, bool inWait, int inThreadLimit = -1)
   {
      mThreadJobId = 0;

      if (!inWorkers)
         return;

      if (!sThreadPoolInit)
      {
         sThreadPoolInit = true;
         for(int i=0;i<MAX_GC_THREADS;i++)
            CreateWorker(i);
      }

      std::lock_guard<std::mutex> l(sThreadPoolLock);

      sgThreadPoolJob = inJob;

      sgThreadCount = inThreadLimit<0 ? MAX_GC_THREADS : std::min((int)MAX_GC_THREADS, inThreadLimit) ;

      int start = std::min(inWorkers, sgThreadCount );

      sAllThreads = (1<<sgThreadCount) - 1;

      sRunningThreads = (1<<start) - 1;

      sLazyThreads = sRunningThreads != sAllThreads;

      for(int i=0;i<start;i++)
         SignalThreadPool(sThreadWake[i],sThreadSleeping[i]);

      if (inWait)
      {
         // Join the workers...
         sThreadJobDoneSleeping = true;
         sThreadJobDone->wait(sThreadPoolLock, []() { return sRunningThreads == false; });
         sThreadJobDoneSleeping = false;

         sAllThreads = 0;
         sgThreadPoolJob = tpjNone;
         sLazyThreads = 0;

         if (sRunningThreads)
         {
            printf("Bad thread stop %d\n", sRunningThreads);
            DebuggerTrap();
         }
      }
   }


   #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
   std::string formatBytes(size_t bytes)
   {
      size_t k = 1<<10;
      size_t meg = 1<<20;

      char strBuf[100];
      if (bytes<k)
         snprintf(strBuf,sizeof(strBuf),"%d", (int)bytes);
      else if (bytes<meg)
         snprintf(strBuf,sizeof(strBuf),"%.2fk", (double)bytes/k);
      else
         snprintf(strBuf,sizeof(strBuf),"%.2fmb", (double)bytes/meg);
      return strBuf;
   }
   #endif


   double tMarkInit;
   double tMarkLocal;
   double tMarkLocalEnd;
   double tMarked;
   #ifdef HXCPP_GC_CONCURRENT
   // Phase stamps of the last MarkAll, for the verbose minor pause breakdown
   double mPhaseMarkStart;
   double mPhaseStatics0;
   double mPhaseStatics1;
   double mPhaseStacks0;
   double mPhaseStacks1;
   double mPhaseMarked;
   #endif
   void MarkAll(bool inGenerational)
   {
      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseMarkStart = __hxcpp_time_stamp();
      #endif
      if (!inGenerational)
      {
         hx::gPrevByteMarkID = hx::gByteMarkID;

         // The most-significant header byte looks like:
         // C nH Odd Even  c c c c
         //  C = "is const alloc bit" - in this case Odd and Even will be false
         // nH = non-hashed const string bit
         // Odd = true if cycle is odd
         // Even = true if cycle is even
         // c c c c = 4 bit cycle code
         //
         hx::gPrevMarkIdMask = ((~hx::gMarkID) & 0x30000000) | HX_GC_CONST_ALLOC_BIT;

         // 4 bits of cycle
         gByteMarkID = (gByteMarkID + 1) & 0x0f;
         if (gByteMarkID & 0x1)
            gByteMarkID |= 0x20;
         else
            gByteMarkID |= 0x10;

         hx::gMarkID = gByteMarkID << 24;
         hx::gMarkIDWithContainer = (gByteMarkID << 24) | IMMIX_ALLOC_IS_CONTAINER;
         gRememberedByteMarkID = gByteMarkID | HX_GC_REMEMBERED;

         #ifdef HX_WATCH
         GCLOG(" non-gen mark byte -> %02x\n", hx::gByteMarkID);
         #endif
         gBlockStack = 0;

         ClearRowMarks();
      }
      else
      {
         #ifdef HX_WATCH
         GCLOG(" generational mark byte -> %02x\n", hx::gByteMarkID);
         #endif
         ClearBlockMarks();
      }

      MEM_STAMP(tMarkInit);

      #ifdef PROFILE_THREAD_USAGE
      for(int i=-1;i<MAX_GC_THREADS;i++)
         sThreadChunkPushCount = sThreadChunkWakes = sThreadMarkCount[i] = sThreadArrayMarkCount[i] = 0;
      #endif



      mMarker.init();

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseStatics0 = __hxcpp_time_stamp();
      #endif

      hx::MarkClassStatics(&mMarker);

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseStatics1 = __hxcpp_time_stamp();
      #endif

      {
      hx::AutoMarkPush info(&mMarker,"Roots","root");

      for(hx::RootSet::iterator i = hx::sgRootSet.begin(); i!=hx::sgRootSet.end(); ++i)
      {
         hx::Object *&obj = **i;
         if (obj)
            hx::MarkObjectAlloc(obj , &mMarker );
      }

      if (hx::sgOffsetRootSet)
         for(hx::OffsetRootSet::iterator i = hx::sgOffsetRootSet->begin(); i!=hx::sgOffsetRootSet->end(); ++i)
         {
            char *ptr = *(char **)(i->first);
            int offset = i->second;
            hx::Object *obj = (hx::Object *)(ptr - offset);

            if (obj)
               hx::MarkObjectAlloc(obj , &mMarker );
         }
      } // automark

      #ifdef PROFILE_COLLECT
      hx::rootObjects = sObjectMarks;
      hx::rootAllocs = sAllocMarks;
      #endif


      {
      hx::AutoMarkPush info(&mMarker,"Zombies","zombie");
      // Mark zombies too....
      for(int i=0;i<hx::sZombieList.size();i++)
         hx::MarkObjectAlloc(hx::sZombieList[i] , &mMarker );
      } // automark

      MEM_STAMP(tMarkLocal);
      hx::localCount = 0;

      mMarker.isGenerational = inGenerational;

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseStacks0 = __hxcpp_time_stamp();
      #endif

      // Mark local stacks
      SortLargeList();
      for(int i=0;i<mLocalAllocs.size();i++)
         MarkLocalAlloc(mLocalAllocs[i] , &mMarker);
      mLargeSortedValid = false;

      #ifdef PROFILE_COLLECT
      hx::localObjects = sObjectMarks;
      hx::localAllocs = sAllocMarks;
      #endif

      MEM_STAMP(tMarkLocalEnd);

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseStacks1 = __hxcpp_time_stamp();
      #endif

      #ifdef HX_MULTI_THREAD_MARKING
         mMarker.releaseJobs();

         // Unleash the workers, and mark with them while they wake up
         StartThreadJobs(tpjMark, MAX_GC_THREADS, false);
         mMarker.processMarkStackHelper();
         JoinThreadJobs();
         // Chunks queued after the helper saw an empty queue and no worker
         //  was left to take them: finish them here (the pool is idle now)
         mMarker.processMarkStackHelper();
      #else
         mMarker.processMarkStack();
      #endif



      MEM_STAMP(tMarked);

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerbose)
         mPhaseMarked = __hxcpp_time_stamp();
      #endif

      hx::FindZombies(mMarker);

      hx::RunFinalizers();

      #ifdef HXCPP_GC_VERIFY
      for(int i=0;i<mAllBlocks.size();i++)
         mAllBlocks[i]->verify("After mark");
      #endif

      #ifdef HX_WATCH
      for(void **watch = hxWatchList; *watch; watch++)
      {
         GCLOG("********* Watch mark : %p %08x\n",*watch, ((unsigned int *)*watch)[-1]);
         GCLOG(" ******** is marked  : %d\n", (((unsigned char *)(*watch))[HX_ENDIAN_MARK_ID_BYTE]== gByteMarkID));
      }
      #endif
   }


   
   #ifdef HX_GC_VERIFY_ALLOC_START
   void verifyAllocStart()
   {
      for(int i=1;i<mAllBlocks.size();i++)
         mAllBlocks[i]->verifyAllocStart();
   }
   #endif

   #ifdef HXCPP_GC_VERIFY
   void VerifyBlockOrder()
   {
      for(int i=1;i<mAllBlocks.size();i++)
      {
         if ( mAllBlocks[i-1]->mPtr >= mAllBlocks[i]->mPtr)
         {
            printf("Bad block order block[%d]=%p >= block[%d]=%p / %d\n", i-1, mAllBlocks[i-1]->mPtr,
                    i, mAllBlocks[i]->mPtr, mAllBlocks.size() );
            DebuggerTrap();
         }
      }
   }
   #endif

   #ifdef HXCPP_GC_CONCURRENT
   void RecordNurseryStart()
   {
      size_t lines = (size_t)mAllBlocks.size()*IMMIX_USEFUL_LINES;
      size_t freeBytes = lines>mRowsInUse ? (lines-mRowsInUse)<<IMMIX_LINE_BITS : 0;
      size_t working = GetWorkingMemory();
      // GetFreeBlock grows the heap while below both limits
      size_t limit = std::min((size_t)sgConcurrentGrowthCap, (size_t)sWorkingMemorySize);
      if (sgHeapGoal && limit>HeapBlockLimit())
         limit = HeapBlockLimit();
      size_t growth = limit>working ? limit-working : 0;
      sgNurseryCapacity = freeBytes + growth;
      sgNurseryVolumeStart = sgAllocationVolume;
      sgEarlyStartArmed = sgHeapFactor>0 && sgConcurrentHadFirstCollect;
   }
   #endif

   void Collect(bool inMajor, bool inForceCompact, bool inLocked,bool inFreeIsFragged)
   {
      PROFILE_COLLECT_SUMMARY_START;

      #ifdef HXCPP_GC_CONCURRENT
      // A concurrent cycle is in flight - ask it to finish soon and wait for
      //  it instead of collecting.  The remark pause rebuilds the free lists,
      //  so the caller can simply retry its allocation.
      if (sgConcurrentCycleActive)
      {
         ConcurrentGcWaitForCycle(inLocked);
         return;
      }
      #endif

      #ifndef HXCPP_SINGLE_THREADED_APP
      // If we set the flag from 0 -> 0xffffffff then we are the collector
      //  otherwise, someone else is collecting at the moment - so wait...
      if (_hx_atomic_compare_exchange((volatile int *)&hx::gPauseForCollect, 0, 0xffffffff) != 0)
      {
         if (inLocked)
         {
            gThreadStateChangeLock->unlock();

            hx::PauseForCollect();

            hx::EnterGCFreeZone();
            gThreadStateChangeLock->lock();
            hx::ExitGCFreeZoneLocked();
         }
         else
         {
            hx::PauseForCollect();
         }
         return;
      }
      #endif

      STAMP(t0)

      HX_GC_TRACY_ZONE_STW("GC collect");

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentT0 = __hxcpp_time_stamp();
      #endif

      // We are the collector - all must wait for us
      LocalAllocator *this_local = 0;
      #ifndef HXCPP_SINGLE_THREADED_APP
      this_local = (LocalAllocator *)(hx::ImmixAllocator *)hx::tlsStackContext;

      if (!inLocked)
         gThreadStateChangeLock->lock();

      for(int i=0;i<mLocalAllocs.size();i++)
         if (mLocalAllocs[i]!=this_local)
            WaitForSafe(mLocalAllocs[i]);
      #endif

      sgIsCollecting = true;
      #ifdef HXCPP_GC_CONCURRENT
      sgConcurrentHadFirstCollect = true;
      #endif

      StopThreadJobs(true);
      #ifdef HXCPP_DEBUG
      sgAllocsSinceLastSpam = 0;
      #endif

      HX_STACK_FRAME("GC", "collect", 0, "GC::collect", __FILE__, __LINE__,0)
      #ifdef SHOW_MEM_EVENTS
      int here = 0;
      GCLOG("=== Collect === %p\n",&here);
      #endif


      #ifdef PROFILE_THREAD_USAGE
      GCLOG("Thread zero waits %d/%d/%d, misses=%d, hits=%d\n", sThreadZeroPokes, sThreadZeroWaits, mFreeBlocks.size(), sThreadZeroMisses, sThreadBlockZeroCount);
      sThreadZeroWaits = 0;
      sThreadZeroPokes = 0;
      sThreadZeroMisses = 0;
      sThreadBlockZeroCount = 0;
      #endif



      #ifdef HXCPP_TELEMETRY
      __hxt_gc_start();
      #endif

      #ifdef HXCPP_GC_CONCURRENT
      // Quick-start: when old-generation pressure calls for a major, start
      //  the concurrent cycle without paying for a stop-the-world minor.
      //  The concurrent markers promote the live nursery as part of the
      //  normal graph walk.
      if (!inForceCompact && !sgConcurrentCycleActive && sgInternalEnable && mAllBlocksCount>0)
      {
         // These stats date from the end of the last collect, so allow some
         //  hysteresis: a declined quick-start means paying for a full
         //  stop-the-world minor instead, which is the pause we are trying
         //  to avoid in cycle-after-cycle steady state.
         double filled = (double)mRowsInUse/(double)(mAllBlocksCount*IMMIX_USEFUL_LINES);
         double projected = filled + (1.0-filled)*mGenerationalRetainEstimate;
         if (inMajor || projected >= sgConcurrentTriggerRatio-0.1)
         {
            HX_GC_TRACY_MESSAGE("GC quick-start (concurrent cycle begin)");

            // Hand the remembered set to the concurrent markers, clearing
            //  the remembered bits so the pessimistic barrier stays armed
            double tQsHandoff0 = __hxcpp_time_stamp();
            for(int i=0;i<mLocalAllocs.size();i++)
            {
               hx::StackContext *ctx = (hx::StackContext *)mLocalAllocs[i];
               if (ctx->mOldReferrers)
               {
                  if (ctx->mOldReferrers->count)
                     hx::sGlobalChunks.addLocked( ctx->mOldReferrers );
                  else
                     hx::sGlobalChunks.free( ctx->mOldReferrers );
                  ctx->mOldReferrers = 0;
               }
            }
            double tQsClear0 = __hxcpp_time_stamp();
            int qsClearedObjects = 0;
            int qsClearedChunks = 0;

            // On a heavily mutating scene the remembered set holds tens of
            //  thousands of objects and these scattered byte writes dominate
            //  the whole pause: split the chunks across the worker pool
            //  (idle here - the cycle has not started). Below a few chunks,
            //  waking the pool (~0.1-0.2ms) costs more than the clear.
            sgClearRememberedChunks.clear();
            for(hx::MarkChunk *c = (hx::MarkChunk *)hx::sGlobalChunks.processList; c; c=c->next)
            {
               sgClearRememberedChunks.push_back(c);
               qsClearedObjects += c->count;
            }
            qsClearedChunks = (int)sgClearRememberedChunks.size();

            if (qsClearedChunks < 8)
            {
               for(int j=0;j<qsClearedChunks;j++)
                  ClearRememberedChunk(sgClearRememberedChunks[j]);
            }
            else
            {
               sgClearRememberedIndex = 0;
               StartThreadJobs(tpjClearRemembered, MAX_GC_THREADS, true);
            }
            sgClearRememberedChunks.clear();

            double tQsStart0 = __hxcpp_time_stamp();
            ConcurrentGcStartCycleLocked();
            double tQsStart1 = __hxcpp_time_stamp();

            for(int i=0;i<mLocalAllocs.size();i++)
               ((hx::StackContext *)mLocalAllocs[i])->mOldReferrers = hx::sGlobalChunks.alloc();

            #ifdef HXCPP_TELEMETRY
            __hxt_gc_end();
            #endif

            if (sgConcurrentVerbose)
               GCLOG("Concurrent GC: quick-start pause %.3fms (stop=%.3f handoff=%.3f clear=%.3f(%d obj/%d chunks) startCycle=%.3f)\n",
                     (__hxcpp_time_stamp()-concurrentT0)*1000.0,
                     (tQsHandoff0-concurrentT0)*1000.0,
                     (tQsClear0-tQsHandoff0)*1000.0,
                     (tQsStart0-tQsClear0)*1000.0,
                     qsClearedObjects, qsClearedChunks,
                     (tQsStart1-tQsStart0)*1000.0);

            sgIsCollecting = false;
            hx::gPauseForCollect = 0x00000000;
            #ifndef HXCPP_SINGLE_THREADED_APP
            for(int i=0;i<mLocalAllocs.size();i++)
            {
               #ifdef HXCPP_SCRIPTABLE
               ((hx::StackContext *)mLocalAllocs[i])->byteMarkId = hx::gByteMarkID;
               #endif
               if (mLocalAllocs[i]!=this_local)
                  ReleaseFromSafe(mLocalAllocs[i]);
            }
            if (!inLocked)
               gThreadStateChangeLock->unlock();
            #endif
            PROFILE_COLLECT_SUMMARY_END;
            return;
         }
      }
      #endif

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentTRemembered0 = __hxcpp_time_stamp();
      #endif

      size_t freeFraggedRows = 0; 
      if (inFreeIsFragged)
      {
         for(int i=mNextFreeBlockOfSize[0]; i<mFreeBlocks.size(); i++)
            freeFraggedRows += mFreeBlocks[i]->GetFreeRows();
      }

      // Now all threads have mTopOfStack & mBottomOfStack set.
      bool generational = false; 

      #ifdef HXCPP_GC_GENERATIONAL
      bool compactSurviors = false;

      if (sGcMode==gcmGenerational)
      {
         for(int i=0;i<mLocalAllocs.size();i++)
         {
            hx::StackContext *ctx = (hx::StackContext *)mLocalAllocs[i];
            if( ctx->mOldReferrers->count )
                hx::sGlobalChunks.addLocked( ctx->mOldReferrers );
            else
                hx::sGlobalChunks.free( ctx->mOldReferrers );
            ctx->mOldReferrers = 0;
         }
      }

      hx::QuickVec<hx::Object *> rememberedSet;
      #ifdef HXCPP_GC_CONCURRENT
      int concurrentRememberedCount = 0;
      // Majors run concurrently: do a minor collect now, and (maybe) kick off
      //  a concurrent mark cycle at the end of this pause.  Only an explicit
      //  compact still uses the classic full stop-the-world path.
      bool concurrentWantCycle = inMajor && !inForceCompact;
      generational = !inForceCompact;
      #else
      generational = !inMajor && !inForceCompact && sGcMode == gcmGenerational;
      #endif
      if (sGcMode==gcmGenerational)
      {
         hx::sGlobalChunks.copyPointers(rememberedSet,!generational);
         #ifdef HXCPP_GC_CONCURRENT
         concurrentRememberedCount = rememberedSet.size();
         #endif
         #ifdef SHOW_MEM_EVENTS
         GCLOG("Patch remembered set marks %d\n", rememberedSet.size());
         #endif
         for(int i=0;i<rememberedSet.size();i++)
            ((unsigned char *)rememberedSet[i])[HX_ENDIAN_MARK_ID_BYTE] = gByteMarkID;
      }
      #endif

      STAMP(t1)

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentTMark0 = __hxcpp_time_stamp();
      #endif

      MarkAll(generational);

      #ifdef HX_GC_VERIFY_GENERATIONAL
      {
         #ifdef SHOW_MEM_EVENTS
         GCLOG("verify generational [\n");
         #endif
         sGcVerifyGenerational = true;
         sgTimeToNextTableUpdate--;
         MarkAll(false);
         sGcVerifyGenerational = false;
         #ifdef SHOW_MEM_EVENTS
         GCLOG("] verify generational\n");
         #endif
      }
      #endif

      STAMP(t2)


      // Sweep blocks

      // Update table entries?  This needs to be done before the gMarkID count clocks
      //  back to the same number
      if (!generational)
         sgTimeToNextTableUpdate--;

      #ifdef HXCPP_GC_CONCURRENT
      // Full (table-updating) reclaims happen in the remark pause of
      //  concurrent cycles - the only classic full collect left is compaction
      bool full = inForceCompact;
      double concurrentTMark1 = __hxcpp_time_stamp();
      double concurrentTCount = concurrentTMark1;
      #else
      bool full = inMajor || (sgTimeToNextTableUpdate<=0) || inForceCompact;
      #endif

      // Setup memory target ...
      // Count free rows, and prep blocks for sorting
      BlockDataStats stats;

      /*
       This reduces the stall time, but adds a bit of background cpu usage
       Might be good to just countRows for non-generational too
      */
      if (!full && generational)
      {
         countRows(stats);
         #ifdef HXCPP_GC_CONCURRENT
         concurrentTCount = __hxcpp_time_stamp();
         #endif
         size_t currentRows = stats.rowsInUse + stats.fraggedRows + freeFraggedRows;
         double filled = (double)(currentRows) / (double)(mAllBlocks.size()*IMMIX_USEFUL_LINES);
         if (filled>0.85)
         {
            // Failure of generational estimation
            int retained = currentRows - mRowsInUse;
            int space = mAllBlocks.size()*IMMIX_USEFUL_LINES - mRowsInUse;
            if (space<retained)
               space = retained;
            if (space<1)
               space = 1;
            mGenerationalRetainEstimate = (double)retained/(double)space;
            #ifdef SHOW_MEM_EVENTS
            GCLOG("Generational retention/fragmentation too high %f, do normal collect\n", mGenerationalRetainEstimate);
            #endif

            #ifdef HX_GC_VERIFY_ALLOC_START
            verifyAllocStart();
            #endif

            #ifdef HXCPP_GC_CONCURRENT
            // Old generation needs collecting - run it concurrently
            concurrentWantCycle = true;
            #else
            generational = false;
            MarkAll(generational);

            sgTimeToNextTableUpdate--;
            full = sgTimeToNextTableUpdate<=0;

            stats.clear();
            reclaimBlocks(full,stats);
            #endif
         }
      }
      else
      {
         reclaimBlocks(full,stats);
      }


      #ifdef HXCPP_GC_GENERATIONAL
      if (compactSurviors)
      {
         MoveSurvivors(&rememberedSet);
      }
      #endif


      #ifdef HXCPP_GC_MOVING
      if (!full)
      {
         double useRatio = (double)(mRowsInUse<<IMMIX_LINE_BITS) / (sWorkingMemorySize);
         #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
            GCLOG("Row use ratio:%f\n", useRatio);
         #endif
         // Could be either expanding, or fragmented...
         if (useRatio>0.75)
         {
            #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
               GCLOG("Do full stats\n", useRatio);
            #endif
            full = true;
            stats.clear();
            reclaimBlocks(full,stats);
         }
      }
      #endif

      if (full)
      {
         #ifdef HXCPP_GC_MOVING
         sgTimeToNextTableUpdate = 7;
         #else
         sgTimeToNextTableUpdate = 15;
         #endif
      }

      size_t oldRowsInUse = mRowsInUse;
      mRowsInUse = stats.rowsInUse + stats.fraggedRows + freeFraggedRows;
      if (full)
         sgLastFullLiveBytes = stats.bytesInUse;

      bool moved = false;

      #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
      GCLOG("Total memory : %s\n", formatBytes(GetWorkingMemory()).c_str());
      GCLOG("  reserved bytes : %s\n", formatBytes(mRowsInUse*IMMIX_LINE_LEN).c_str());
      if (full)
      {
         GCLOG("  active bytes   : %s\n", formatBytes(stats.bytesInUse).c_str());
         GCLOG("  active ratio   : %f\n", (double)stats.bytesInUse/( mRowsInUse*IMMIX_LINE_LEN));
         GCLOG("  fragged blocks : %d (%.1f%%)\n", stats.fraggedBlocks, stats.fraggedBlocks*100.0/mAllBlocks.size() );
         GCLOG("  fragged score  : %f\n", (double)stats.fragScore/mAllBlocks.size() );
      }
      GCLOG("  large size   : %s\n", formatBytes(mLargeAllocated).c_str());
      GCLOG("  empty blocks : %d (%.1f%%)\n", stats.emptyBlocks, stats.emptyBlocks*100.0/mAllBlocks.size());
      #endif

      size_t bytesInUse = mRowsInUse<<IMMIX_LINE_BITS;

      STAMP(t3)


      #ifdef HXCPP_TELEMETRY
      // Detect deallocations - TODO: add STAMP() ?
      __hxt_gc_after_mark(gByteMarkID, HX_ENDIAN_MARK_ID_BYTE);
      #endif

      // Sweep large

      // Manage recycle size ?
      //  clear old frames recycle objects
      int l2 = largeObjectRecycle.size();
      for(int i=0;i<largeObjectRecycle.size();i++)
         HxFree(largeObjectRecycle[i]);
      largeObjectRecycle.setSize(0);

      size_t recycleRemaining = 0;
      #ifdef RECYCLE_LARGE
      if (!inForceCompact)
         recycleRemaining = mLargeAllocForceRefresh;
      #endif

      int idx = 0;
      int l0 = mLargeList.size();
      while(idx<mLargeList.size())
      {
         unsigned int *blob = mLargeList[idx];
         if ( (blob[1] & IMMIX_ALLOC_MARK_ID) != hx::gMarkID )
         {
            unsigned int size = *blob;
            mLargeAllocated -= size;
            if (size < recycleRemaining)
            {
               recycleRemaining -= size;
               largeObjectRecycle.push(blob);
            }
            else
            {
               HxFree(blob);
            }

            mLargeList.qerase(idx);
         }
         else
            idx++;
      }

      int l1 = mLargeList.size();

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentTLarge = __hxcpp_time_stamp();
      #endif

      STAMP(t4)

      bool defragged = false;

      // Compact/Defrag?
      #if defined(HXCPP_GC_MOVING) && defined(HXCPP_VISIT_ALLOCS)
      if (full)
      {
         bool doRelease = false;

         if (inForceCompact)
            doRelease = true;
         else
         {
            size_t mem = mRowsInUse<<IMMIX_LINE_BITS;
            size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, mem/100 * (size_t)hx::sgTargetFreeSpacePercentage );
            targetFree = std::min(targetFree, (size_t)sgMaximumFreeSpace );
            sWorkingMemorySize = std::max( mem + targetFree, (size_t)hx::sgMinimumWorkingMemory);

            size_t allMem = GetWorkingMemory();
            // 8 Meg too much?
            size_t allowExtra = std::max( (size_t)8*1024*1024, sWorkingMemorySize*5/4 );

            if ( allMem > sWorkingMemorySize + allowExtra )
            {
               #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
               int releaseGroups = (int)((allMem - sWorkingMemorySize) / (IMMIX_BLOCK_SIZE<<IMMIX_BLOCK_GROUP_BITS));
               if (releaseGroups)
                  GCLOG("Try to release %d groups\n", releaseGroups );
               #endif
               doRelease = true;
            }
         }


         bool isFragged = stats.fragScore > mAllBlocks.size()*FRAG_THRESH;
         if (doRelease || isFragged || hx::gAlwaysMove)
         {
            if (isFragged && sgTimeToNextTableUpdate>3)
               sgTimeToNextTableUpdate = 3;
            calcMoveOrder( );

            // Borrow some blocks to ensuure space to defrag into
            int workingBlocks = mAllBlocks.size()*3/2 - stats.emptyBlocks;
            int borrowed = 0;
            while( mAllBlocks.size()<workingBlocks )
            {
               bool dummy = false;
               if (!AllocMoreBlocks(dummy, true))
                  break;
               doRelease = true;
               borrowed++;
            }
            stats.emptyBlocks += borrowed;
            #if defined(SHOW_FRAGMENTATION)
               GCLOG("Borrowed %d groups for %d target blocks\n", borrowed, workingBlocks);
            #endif

            MoveBlockJob job(mAllBlocks);

            if (MoveBlocks(job,stats) || doRelease)
            {
               if (doRelease)
               {
                  size_t mem = mRowsInUse<<IMMIX_LINE_BITS;
                  size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, bytesInUse/100 *hx::sgTargetFreeSpacePercentage );
                  targetFree = std::min(targetFree, (size_t)sgMaximumFreeSpace );
                  size_t targetMem = std::max( mem + targetFree, (size_t)hx::sgMinimumWorkingMemory) +
                                        (2<<(IMMIX_BLOCK_GROUP_BITS+IMMIX_BLOCK_BITS));

                  if (inForceCompact)
                     targetMem = 0;
                  size_t have = GetWorkingMemory();
                  if (targetMem<have)
                  {
                     size_t releaseSize = have - targetMem;
                     #ifdef SHOW_FRAGMENTATION
                     GCLOG(" Release %s bytes to leave %s\n", formatBytes(releaseSize).c_str(), formatBytes(targetMem).c_str() );
                     #endif

                     int releasedBlocks = releaseEmptyGroups(stats, releaseSize);
                     #ifdef SHOW_FRAGMENTATION
                     int releasedGroups = releasedBlocks >> IMMIX_BLOCK_GROUP_BITS;
                     GCLOG(" Released %s, %d groups\n", formatBytes((size_t)releasedBlocks<<IMMIX_BLOCK_BITS).c_str(), releasedGroups );
                     #endif
                  }
               }

               // Reduce sWorkingMemorySize now we have defragged
               #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
               GCLOG("After compacting---\n");
               GCLOG("  total memory : %s\n", formatBytes(GetWorkingMemory()).c_str() );
               GCLOG("  total needed : %s\n", formatBytes((size_t)mRowsInUse*IMMIX_LINE_LEN).c_str() );
               GCLOG("  for bytes    : %s\n", formatBytes(bytesInUse).c_str() );
               GCLOG("  empty blocks : %d (%.1f%%)\n", stats.emptyBlocks, stats.emptyBlocks*100.0/mAllBlocks.size());
               GCLOG("  fragged blocks : %d (%.1f%%)\n", stats.fraggedBlocks, stats.fraggedBlocks*100.0/mAllBlocks.size() );
               #endif
            }

            std::stable_sort(&mAllBlocks[0], &mAllBlocks[0] + mAllBlocks.size(), SortByBlockPtr );

            #ifdef HXCPP_GC_VERIFY
            VerifyBlockOrder();
            #endif
         }
      }
      #endif


      STAMP(t5)

      size_t mem = mRowsInUse<<IMMIX_LINE_BITS;
      size_t baseMem = full ? bytesInUse : mem;
      #ifdef HXCPP_GC_DYNAMIC_SIZE
      size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, (size_t)(baseMem * profileCollectSummary.spaceFactor ) );
      #else
      size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, baseMem/100 *hx::sgTargetFreeSpacePercentage );
      #endif
      targetFree = std::min(targetFree, (size_t)sgMaximumFreeSpace );
      // Only adjust if non-generational
      if (!generational)
         sWorkingMemorySize = std::max( mem + targetFree, (size_t)hx::sgMinimumWorkingMemory);

      #if defined(SHOW_FRAGMENTATION) || defined(SHOW_MEM_EVENTS)
      GCLOG("Target memory %s, using %s\n",  formatBytes(sWorkingMemorySize).c_str(), formatBytes(mem).c_str() );
      #endif

      // Large alloc target
      int blockSize =  mAllBlocks.size()<<IMMIX_BLOCK_BITS;
      if (blockSize > mLargeAllocSpace)
         mLargeAllocSpace = blockSize;
      mLargeAllocForceRefresh = mLargeAllocated + mLargeAllocSpace;

      mTotalAfterLastCollect = MemUsage();

      #ifdef HXCPP_GC_GENERATIONAL
      if (generational)
      {
         // TODO - include large too?
         int retained = mRowsInUse - oldRowsInUse;
         int space = mAllBlocks.size()*IMMIX_USEFUL_LINES - oldRowsInUse;
         if (space<retained)
            space = retained;

         mGenerationalRetainEstimate = (double)retained/(double)space;
      }
      else
      {
         // move towards 0.2
         mGenerationalRetainEstimate += (0.2-mGenerationalRetainEstimate)*0.25;
      }

      double filled_ratio = (double)mRowsInUse/(double)(mAllBlocksCount*IMMIX_USEFUL_LINES);
      double after_gen = filled_ratio + (1.0-filled_ratio)*mGenerationalRetainEstimate;

      #ifdef HXCPP_GC_CONCURRENT
      // Stay generational; old-generation pressure starts a concurrent cycle
      sGcMode = gcmGenerational;
      if (generational && after_gen >= sgConcurrentTriggerRatio)
         concurrentWantCycle = true;
      #else
      if (after_gen<0.75)
      {
         sGcMode = gcmGenerational;
      }
      else
      {
         sGcMode = gcmFull;
         // What was I thinking here?  This breaks #851
         //gByteMarkID |= 0x30;
      }
      #endif

      #ifdef SHOW_MEM_EVENTS
      GCLOG("filled=%.2f%% + estimate = %.2f%% = %.2f%% -> %s\n",
            filled_ratio*100, mGenerationalRetainEstimate*100, after_gen*100, sGcMode==gcmFull?"Full":"Generational");
      #endif

      #endif

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentTFree0 = __hxcpp_time_stamp();
      #endif

      createFreeList();

      #ifdef HXCPP_GC_CONCURRENT
      double concurrentTFree1 = __hxcpp_time_stamp();
      bool concurrentStartCycle = concurrentWantCycle && !sgConcurrentCycleActive &&
                                sgInternalEnable && !inForceCompact;
      if (!concurrentStartCycle)
         backgroundProcessFreeList(true);
      // else: the worker pool belongs to the concurrent markers until remark
      #else
      // This saves some running/stall time, but increases the total CPU usage
      // Delaying it until just before the block is used to improve the cache locality
      backgroundProcessFreeList(true);
      #endif

      mAllBlocksCount   = mAllBlocks.size();
      mCurrentRowsInUse = mRowsInUse;

      #ifdef SHOW_MEM_EVENTS
      GCLOG("Collect Done\n");
      #endif

      #ifdef PROFILE_COLLECT
      STAMP(t6)
      double period = t6-sLastCollect;
      sLastCollect=t6;
      GCLOG("Collect time %s total=%.2fms =%.1f%%\n  setup=%.2f\n  %s=%.2f(init=%.2f/roots=%.2f %d+%d/loc=%.2f*%d %d+%d/mark=%.2f %d+%d/fin=%.2f*%d/ids=%.2f)\n  reclaim=%.2f\n  large(%d->%d, recyc %d)=%.2f\n  defrag=%.2f\n",
               generational ? "gen" : "std",
              (t6-t0)*1000, (t6-t0)*100.0/period, // total %
              (t1-t0)*1000, // sync/setup
              generational ? "mark gen" : "mark", (t2-t1)*1000,
                      (tMarkInit-t1)*1000,
                      (tMarkLocal-tMarkInit)*1000,  hx::rootObjects, hx::rootAllocs,
                      (tMarkLocalEnd-tMarkLocal)*1000, hx::localCount, hx::localObjects-hx::rootObjects, hx::localAllocs-hx::rootAllocs,
                      (tMarked-tMarkLocalEnd)*1000, sObjectMarks-hx::localObjects, sAllocMarks-hx::localAllocs,
                      (hx::tFinalizers-tMarked)*1000, hx::finalizerCount,
                      (t2-hx::tFinalizers)*1000,
              (t3-t2)*1000, // reclaim
              l0, l1, l2, (t4-t3)*1000, // large
              (t5-t4)*1000 // defrag
              );
      sObjectMarks = sAllocMarks = 0;

      #endif

      #ifdef PROFILE_THREAD_USAGE
      GCLOG("Thread chunks:%d, wakes=%d\n", sThreadChunkPushCount, sThreadChunkWakes);
      for(int i=-1;i<MAX_GC_THREADS;i++)
        GCLOG(" thread %d] %d + %d\n", i, sThreadMarkCount[i], sThreadArrayMarkCount[i]);
      GCLOG("Locking spins  : %d\n", sSpinCount);
      sSpinCount = 0;
      #endif

      #ifdef HXCPP_GC_GENERATIONAL
      if (sGcMode==gcmGenerational)
         for(int i=0;i<mLocalAllocs.size();i++)
         {
            hx::StackContext *ctx = (hx::StackContext *)mLocalAllocs[i];
            ctx->mOldReferrers = hx::sGlobalChunks.alloc();
         }
      #endif


      #ifdef HXCPP_GC_VERIFY
      VerifyBlockOrder();
      #endif

      for(int i=0;i<LOCAL_POOL_SIZE;i++)
      {
         LocalAllocator *l = mLocalPool[i];
         if (l)
            ClearPooledAlloc(l);
      }

      #ifdef HXCPP_TELEMETRY
      __hxt_gc_end();
      #endif

      HX_GC_TRACY_MESSAGE(generational ? "GC minor collect" : "GC full collect");
      HX_GC_TRACY_PLOT("GC/used (MB)", (double)MemUsage()/(1024.0*1024.0));
      HX_GC_TRACY_PLOT("GC/reserved (MB)", (double)MemReserved()/(1024.0*1024.0));

      #ifdef HXCPP_GC_CONCURRENT
      sgConcurrentGrowthCap = (mRowsInUse<<IMMIX_LINE_BITS) + mLargeAllocated + sgConcurrentNurseryBudget;
      RecordNurseryStart();

      double concurrentTPrep1 = __hxcpp_time_stamp();
      if (concurrentStartCycle)
      {
         HX_GC_TRACY_MESSAGE("GC concurrent cycle starting");
         ConcurrentGcStartCycleLocked();
      }
      double concurrentTCycleStart = __hxcpp_time_stamp() - concurrentTPrep1;

      {
         double pauseMs = (__hxcpp_time_stamp()-concurrentT0)*1000.0;
         if (generational)
         {
            sgMinorPauseCount += 1;
            sgMinorLastMs = pauseMs;
            if (pauseMs>sgMinorMaxMs)
               sgMinorMaxMs = pauseMs;
            sgMinorTotalMs += pauseMs;
            sgMinorStopMs += (concurrentTMark0-concurrentT0)*1000.0;
            sgMinorMarkMs += (concurrentTMark1-concurrentTMark0)*1000.0;
            sgMinorSweepPrepMs += (concurrentTPrep1-concurrentTMark1)*1000.0;
            sgMinorCycleStartMs += concurrentTCycleStart*1000.0;
         }
         else
         {
            sgFullPauseCount += 1;
            sgFullTotalMs += pauseMs;
         }
      }

      if (sgConcurrentVerbose)
         GCLOG("Concurrent GC: %s pause %.3fms (stop=%.3f mark=%.3f sweepPrep=%.3f cycleStart=%.3f)%s\n",
               generational ? "minor" : "full",
               (__hxcpp_time_stamp()-concurrentT0)*1000.0,
               (concurrentTMark0-concurrentT0)*1000.0,
               (concurrentTMark1-concurrentTMark0)*1000.0,
               (concurrentTPrep1-concurrentTMark1)*1000.0,
               concurrentTCycleStart*1000.0,
               concurrentStartCycle ? " (cycle started)" : "");
      if (sgConcurrentVerbose && generational)
         GCLOG("Concurrent GC: minor phases wait=%.3f remembered=%.3f(%d) markInit=%.3f statics=%.3f roots=%.3f stacks=%.3f mark=%.3f finalizers=%.3f countRows=%.3f large=%.3f other=%.3f freeList=%.3f zeroStart=%.3f blocks=%d free=%d\n",
               (concurrentTRemembered0-concurrentT0)*1000.0,
               (concurrentTMark0-concurrentTRemembered0)*1000.0, concurrentRememberedCount,
               (mPhaseStatics0-mPhaseMarkStart)*1000.0,
               (mPhaseStatics1-mPhaseStatics0)*1000.0,
               (mPhaseStacks0-mPhaseStatics1)*1000.0,
               (mPhaseStacks1-mPhaseStacks0)*1000.0,
               (mPhaseMarked-mPhaseStacks1)*1000.0,
               (concurrentTMark1-mPhaseMarked)*1000.0,
               (concurrentTCount-concurrentTMark1)*1000.0,
               (concurrentTLarge-concurrentTCount)*1000.0,
               (concurrentTFree0-concurrentTLarge)*1000.0,
               (concurrentTFree1-concurrentTFree0)*1000.0,
               (concurrentTPrep1-concurrentTFree1)*1000.0,
               (int)mAllBlocks.size(), (int)mFreeBlocks.size());
      #endif

      sgIsCollecting = false;


      hx::gPauseForCollect = 0x00000000;
      #ifndef HXCPP_SINGLE_THREADED_APP
         for(int i=0;i<mLocalAllocs.size();i++)
         {
            #ifdef HXCPP_SCRIPTABLE
            ((hx::StackContext *)mLocalAllocs[i])->byteMarkId = hx::gByteMarkID;
            #endif
            if (mLocalAllocs[i]!=this_local)
               ReleaseFromSafe(mLocalAllocs[i]);
         }

         if (!inLocked)
            gThreadStateChangeLock->unlock();
      #else
        #ifdef HXCPP_SCRIPTABLE
        hx::gMainThreadContext->byteMarkId = hx::gByteMarkID;
        #endif
      #endif


      PROFILE_COLLECT_SUMMARY_END;
   }

   #ifdef HXCPP_GC_CONCURRENT

   // Push every root (statics, gc roots, zombies, conservative thread stacks)
   //  onto the global mark queue without recursing into them.
   void ConcurrentMarkRoots()
   {
      mMarker.init();
      mMarker.isGenerational = false;

      hx::MarkClassStatics(&mMarker);

      for(hx::RootSet::iterator i = hx::sgRootSet.begin(); i!=hx::sgRootSet.end(); ++i)
      {
         hx::Object *&obj = **i;
         if (obj)
            hx::MarkObjectAlloc(obj , &mMarker );
      }

      if (hx::sgOffsetRootSet)
         for(hx::OffsetRootSet::iterator i = hx::sgOffsetRootSet->begin(); i!=hx::sgOffsetRootSet->end(); ++i)
         {
            char *ptr = *(char **)(i->first);
            int offset = i->second;
            hx::Object *obj = (hx::Object *)(ptr - offset);
            if (obj)
               hx::MarkObjectAlloc(obj , &mMarker );
         }

      for(int i=0;i<hx::sZombieList.size();i++)
         hx::MarkObjectAlloc(hx::sZombieList[i] , &mMarker );

      SortLargeList();
      for(int i=0;i<mLocalAllocs.size();i++)
         MarkLocalAlloc(mLocalAllocs[i] , &mMarker);
      mLargeSortedValid = false;

      mMarker.releaseJobs();
   }


   // Called at the end of a minor collect's pause: flip the mark ids, arm
   //  the concurrent write barriers and snapshot the roots.  The coordinator
   //  thread takes over once the world resumes.
   void ConcurrentGcStartCycleLocked()
   {
      // Flip mark ids - every existing allocation becomes "white"
      hx::gPrevByteMarkID = hx::gByteMarkID;
      hx::gPrevMarkIdMask = ((~hx::gMarkID) & 0x30000000) | HX_GC_CONST_ALLOC_BIT;

      gByteMarkID = (gByteMarkID + 1) & 0x0f;
      if (gByteMarkID & 0x1)
         gByteMarkID |= 0x20;
      else
         gByteMarkID |= 0x10;

      hx::gMarkID = gByteMarkID << 24;
      hx::gMarkIDWithContainer = (gByteMarkID << 24) | IMMIX_ALLOC_IS_CONTAINER;
      gRememberedByteMarkID = gByteMarkID | HX_GC_REMEMBERED;
      gBlockStack = 0;

      // Size + zero the shadow row slab, with headroom for heap growth.
      // Grow geometrically so steadily-growing heaps do not pay for a
      //  fresh allocation + zero inside this pause every cycle.
      int needed = gBlockInfo ? gBlockInfo->size() : 0;
      int capacity = needed + needed/2 + (8<<IMMIX_BLOCK_GROUP_BITS);
      if (capacity > sgConcurrentShadowCapacity)
      {
         int grown = sgConcurrentShadowCapacity*2;
         if (capacity < grown)
            capacity = grown;
         if (sgConcurrentShadowRows)
            HxFree(sgConcurrentShadowRows);
         sgConcurrentShadowRows = (unsigned char *)HxAlloc( (size_t)capacity * IMMIX_LINES );
         sgConcurrentShadowCapacity = capacity;
         sgConcurrentShadowZeroed = false;
      }
      if (!sgConcurrentShadowZeroed)
         ZERO_MEM(sgConcurrentShadowRows, (size_t)sgConcurrentShadowCapacity * IMMIX_LINES);
      sgConcurrentShadowZeroed = false;

      // Concurrent markers index gBlockInfo while mutators may add blocks -
      //  reserve capacity now so growth never reallocates mid-cycle
      if (gBlockInfo)
         gBlockInfo->safeReserveExtra(capacity - gBlockInfo->size());

      // Arm the concurrent write barriers + allocate-black.  The mutators are
      //  all stopped at safe points, so they observe this consistently.
      hx::gConcurrentGcMarkActive = 1;
      sgCycleStartClaimedLines = (size_t)sgFreeListClaimedLines;
      sgCycleGrownBlocks = 0;

      ConcurrentMarkRoots();

      ConcurrentGcEnsureCoordinator();

      {
         std::lock_guard<std::mutex> l(*sgConcurrentLock);
         sgConcurrentCycleActive = 1;
         sgConcurrentWake->notify_all();
      }

      #ifdef SHOW_MEM_EVENTS
      GCLOG("Concurrent GC: concurrent cycle started (mark byte %02x)\n", gByteMarkID);
      #endif
   }


   // The final, short stop-the-world phase of a concurrent cycle: re-scan
   //  roots and stacks, drain the residual mark queue + dirty objects, run
   //  finalizers and prepare the heap for reuse (sweep accounting).
   // One remark attempt.  Unless inFinal, the drain is time-boxed: on budget
   //  overrun the world is resumed and false returned so the coordinator can
   //  continue marking concurrently and try again.
   bool ConcurrentRemark(bool inFinal)
   {
      HX_GC_TRACY_ZONE_STW("GC remark");

      double tLock0 = __hxcpp_time_stamp();
      gThreadStateChangeLock->lock();
      // Verbose diagnostics: a slow stop phase is almost always a mutator
      //  thread blocked in a long native call without a GC free zone
      //  (e.g. a driver call waiting on vsync) - name the offender so it
      //  can be tracked down instead of showing up as a big opaque pause.
      double tAfterLock = __hxcpp_time_stamp();
      if (sgConcurrentVerbose && (tAfterLock-tLock0)*1000.0 > 0.5)
         GCLOG("Concurrent GC: remark lock wait %.3fms\n", (tAfterLock-tLock0)*1000.0);
      _hx_atomic_compare_exchange((volatile int *)&hx::gPauseForCollect, 0, 0xffffffff);

      for(int i=0;i<mLocalAllocs.size();i++)
      {
         double tw0 = __hxcpp_time_stamp();
         WaitForSafe(mLocalAllocs[i]);
         double twd = (__hxcpp_time_stamp()-tw0)*1000.0;
         if (sgConcurrentVerbose && twd > 0.5)
            GCLOG("Concurrent GC: remark WaitForSafe(alloc %d of %d) %.3fms\n", i, mLocalAllocs.size(), twd);
      }

      sgIsCollecting = true;

      #ifdef HXCPP_TELEMETRY
      __hxt_gc_start();
      #endif

      // Flush per-thread gray (shade) and dirty chunks
      for(int i=0;i<mLocalAllocs.size();i++)
      {
         hx::StackContext *ctx = (hx::StackContext *)mLocalAllocs[i];
         if (ctx->mOldReferrers)
         {
            if (ctx->mOldReferrers->count)
               hx::sGlobalChunks.addLocked( ctx->mOldReferrers );
            else
               hx::sGlobalChunks.free( ctx->mOldReferrers );
            ctx->mOldReferrers = 0;
         }
         if (ctx->mConcurrentDirty)
         {
            if (ctx->mConcurrentDirty->count)
               ConcurrentGcPushDirtyChunk( ctx->mConcurrentDirty );
            else
               hx::sGlobalChunks.free( ctx->mConcurrentDirty );
            ctx->mConcurrentDirty = 0;
         }
      }

      double tRoots0 = __hxcpp_time_stamp();

      // Re-scan roots & stacks - catches references that migrated to the
      //  stack/registers/statics during concurrent marking
      ConcurrentMarkRoots();

      double tDirty0 = __hxcpp_time_stamp();
      int dirtyCount = 0;

      // Queue marked dirty objects for a consistent re-scan
      mMarker.init();
      mMarker.isGenerational = false;
      while(sgConcurrentDirtyList)
      {
         hx::MarkChunk *chunk = (hx::MarkChunk *)sgConcurrentDirtyList;
         sgConcurrentDirtyList = chunk->next;
         chunk->next = 0;
         for(int i=0;i<chunk->count;i++)
         {
            hx::Object *obj = chunk->stack[i];
            unsigned char &mark = ((unsigned char *)obj)[HX_ENDIAN_MARK_ID_BYTE];
            if ( (mark & FULL_MARK_BYTE_MASK) == (gByteMarkID & FULL_MARK_BYTE_MASK) )
            {
               // Clear the remembered bit and re-scan
               mark = (unsigned char)gByteMarkID;
               mMarker.pushObj(obj);
               dirtyCount++;
            }
            else
            {
               // Not marked (yet) - clear the remembered bit so any further
               //  mutation re-queues it if this is not the final attempt
               mark &= ~HX_GC_REMEMBERED;
            }
         }
         chunk->count = 0;
         hx::sGlobalChunks.free(chunk);
      }
      mMarker.releaseJobs();

      double tDrain0 = __hxcpp_time_stamp();

      // Drain everything that is left, world stopped.  Waking the worker
      //  pool costs ~0.1-0.2ms, so small queues are drained inline.
      int queuedChunks = 0;
      for(hx::MarkChunk *c = (hx::MarkChunk *)hx::sGlobalChunks.processList; c && queuedChunks<6; c=c->next)
         queuedChunks++;
      bool overBudget = false;
      if (queuedChunks<6 && dirtyCount<256)
      {
         // Small queue: drain inline (waking the worker pool costs
         //  ~0.1-0.2ms), but still under the time budget - a small chunk
         //  count can still open deep newly-reachable subgraphs, which
         //  used to blow way past the budget on slow cores
         mMarker.init();
         if (inFinal)
            mMarker.processMarkStack();
         else
            overBudget = !mMarker.processMarkStackBudgeted(tDrain0 + sgConcurrentRemarkBudgetMs*0.001);
         mMarker.releaseJobs();
      }
      else
      {
         StartThreadJobs(tpjMark, MAX_GC_THREADS, false);
         while(true)
         {
            if (!sRunningThreads)
               break;
            if (!inFinal && (__hxcpp_time_stamp()-tDrain0)*1000.0 > sgConcurrentRemarkBudgetMs)
            {
               overBudget = true;
               break;
            }
            std::this_thread::sleep_for( std::chrono::microseconds(25) );
         }
         StopThreadJobs(overBudget);
      }

      if (overBudget)
      {
         // Too much live data surfaced - resume the world, keep marking
         //  concurrently (interrupted jobs are back on the queue) and retry.
         // Everything done so far is idempotent; queued objects are
         //  already marked, so they stay queued across the retry.
         if (sgConcurrentVerbose)
            GCLOG("Concurrent GC: remark over budget (%.2fms) - retrying concurrently\n",
                  (__hxcpp_time_stamp()-tDrain0)*1000.0);

         for(int i=0;i<mLocalAllocs.size();i++)
            ((hx::StackContext *)mLocalAllocs[i])->mOldReferrers = hx::sGlobalChunks.alloc();

         sgIsCollecting = false;
         hx::gPauseForCollect = 0x00000000;
         for(int i=0;i<mLocalAllocs.size();i++)
            ReleaseFromSafe(mLocalAllocs[i]);
         gThreadStateChangeLock->unlock();
         return false;
      }

      // DIAG: mark-completeness verifier (env HXCPP_GC_CONCURRENT_VERIFY).
      // Marking is complete here and the world is stopped; re-mark from every
      // root with the current mark id. Already-marked (correct) objects are
      // gated out, so a correct collector marks nothing. Any object marked now
      // was reachable yet left white by the concurrent pass = the bug; it is
      // logged (and marked, averting the imminent use-after-free).
      // Reached only on a successful remark (drain completed, not over budget),
      // i.e. marking is complete for this cycle - so verify every cycle, not
      // just the rare forced-final attempt.
      if (sgConcurrentVerify)
      {
         static int sVerifyPasses = 0;
         if ((sVerifyPasses++ % 50) == 0)
         {
            static FILE *hb = fopen("/tmp/cppia_gcverify.log", "w");
            if (hb) { fprintf(hb, "verify pass #%d ran\n", sVerifyPasses); fflush(hb); }
         }
         sInConcurrentVerifyPass = true;
         mMarker.init();
         mMarker.isGenerational = false;
         hx::MarkClassStatics(&mMarker);
         for(hx::RootSet::iterator i = hx::sgRootSet.begin(); i!=hx::sgRootSet.end(); ++i)
         {
            hx::Object *&obj = **i;
            if (obj) hx::MarkObjectAlloc(obj, &mMarker);
         }
         if (hx::sgOffsetRootSet)
            for(hx::OffsetRootSet::iterator i = hx::sgOffsetRootSet->begin(); i!=hx::sgOffsetRootSet->end(); ++i)
            {
               char *ptr = *(char **)(i->first);
               hx::Object *obj = (hx::Object *)(ptr - i->second);
               if (obj) hx::MarkObjectAlloc(obj, &mMarker);
            }
         for(int i=0;i<hx::sZombieList.size();i++)
            hx::MarkObjectAlloc(hx::sZombieList[i], &mMarker);
         SortLargeList();
         for(int i=0;i<mLocalAllocs.size();i++)
            MarkLocalAlloc(mLocalAllocs[i], &mMarker);
         mLargeSortedValid = false;
         mMarker.processMarkStack();
         mMarker.releaseJobs();
         sInConcurrentVerifyPass = false;
      }

      double tFinal0 = __hxcpp_time_stamp();
      hx::FindZombies(mMarker);
      hx::RunFinalizers();

      // Concurrent phase is over - barriers off, allocation back to nursery
      hx::gConcurrentGcMarkActive = 0;

      #ifdef HXCPP_TELEMETRY
      __hxt_gc_after_mark(gByteMarkID, HX_ENDIAN_MARK_ID_BYTE);
      #endif

      // Sweep large objects now, while the world is stopped and marking is
      //  complete: an unmarked header here provably means dead.  This must
      //  NOT run concurrently - freshly allocated nursery larges also have
      //  zero mark headers and would be freed alive.
      for(int i=0;i<largeObjectRecycle.size();i++)
         HxFree(largeObjectRecycle[i]);
      largeObjectRecycle.setSize(0);

      size_t recycleRemaining = 0;
      #ifdef RECYCLE_LARGE
      recycleRemaining = mLargeAllocForceRefresh;
      #endif

      int largeIdx = 0;
      while(largeIdx<mLargeList.size())
      {
         unsigned int *blob = mLargeList[largeIdx];
         if ( (blob[1] & IMMIX_ALLOC_MARK_ID) != hx::gMarkID )
         {
            unsigned int size = *blob;
            mLargeAllocated -= size;
            if (size < recycleRemaining)
            {
               recycleRemaining -= size;
               largeObjectRecycle.push(blob);
            }
            else
               HxFree(blob);

            mLargeList.qerase(largeIdx);
         }
         else
            largeIdx++;
      }

      // Sweep preparation happens concurrently after this pause.  Snapshot
      //  the block list (it may grow while we sweep) and advance the claim
      //  epoch: blocks claimed from here on have an active owner the sweeper
      //  and the publish pause must not disturb.  Blocks still owned from
      //  during the cycle stay out of circulation (GetNextFree skips owned
      //  blocks) until the sweeper has swapped their shadow rows in - this
      //  matters because their allocate-black contents are only recorded in
      //  the shadow slab.
      mConcurrentSweepList.setSize(mAllBlocks.size());
      if (mAllBlocks.size())
         memcpy(&mConcurrentSweepList[0], &mAllBlocks[0], mAllBlocks.size()*sizeof(void *));
      sgConcurrentEpoch++;

      // Re-arm the generational write barrier channels
      for(int i=0;i<mLocalAllocs.size();i++)
      {
         hx::StackContext *ctx = (hx::StackContext *)mLocalAllocs[i];
         ctx->mOldReferrers = hx::sGlobalChunks.alloc();
      }

      for(int i=0;i<LOCAL_POOL_SIZE;i++)
      {
         LocalAllocator *l = mLocalPool[i];
         if (l)
            ClearPooledAlloc(l);
      }

      if (sgConcurrentVerbose)
      {
         double tEnd = __hxcpp_time_stamp();
         GCLOG("Concurrent GC remark: stop=%.3f roots=%.3f dirty=%.3f(%d) drain=%.3f final=%.3f ms\n",
            (tRoots0-tLock0)*1000, (tDirty0-tRoots0)*1000, (tDrain0-tDirty0)*1000, dirtyCount,
            (tFinal0-tDrain0)*1000, (tEnd-tFinal0)*1000);
      }

      sgIsCollecting = false;
      hx::gPauseForCollect = 0x00000000;

      for(int i=0;i<mLocalAllocs.size();i++)
      {
         #ifdef HXCPP_SCRIPTABLE
         ((hx::StackContext *)mLocalAllocs[i])->byteMarkId = hx::gByteMarkID;
         #endif
         ReleaseFromSafe(mLocalAllocs[i]);
      }

      gThreadStateChangeLock->unlock();
      return true;
   }


   // Concurrent sweep preparation: swap shadow row marks into place and
   //  recount every block while the mutators run.  Per-block exclusion
   //  against allocators uses the existing mZeroLock claim.
   void ConcurrentSweep(BlockDataStats &outStats, bool inScrub)
   {
      HX_GC_TRACY_ZONE_CONCURRENT("GC concurrent sweep");

      outStats.clear();
      int epoch = sgConcurrentEpoch;

      int remaining = mConcurrentSweepList.size();
      while(remaining>0)
      {
         for(int i=0;i<mConcurrentSweepList.size();i++)
         {
            BlockDataInfo *info = mConcurrentSweepList[i];
            if (!info)
               continue;

            if (_hx_atomic_compare_exchange(&info->mZeroLock, 0, 1) != 0)
               continue;   // an allocator is zeroing/reclaiming it - retry

            info->concurrentSwapShadowRows();

            if (info->mOwned && info->mConcurrentOwnEpoch==epoch)
            {
               // Claimed since the remark pause - it has a live bump
               //  allocator.  Rows are swapped (safe - owners never touch
               //  row marks) but leave all allocation state alone.
               unsigned char *rowMarked = info->mPtr->mRowMarked;
               int used = 0;
               for(int r=IMMIX_HEADER_LINES;r<IMMIX_LINES;r++)
                  used += rowMarked[r];
               outStats.rowsInUse += used;
               // Its stale alloc-start data must still go before the mark id
               //  wraps (only the sweeper thread uses this flag)
               if (inScrub)
                  info->mConcurrentScrubPending = true;
               std::atomic_thread_fence(std::memory_order_release);
               info->mZeroLock = 0;
            }
            else if (inScrub || info->mConcurrentScrubPending)
            {
               info->mConcurrentScrubPending = false;
               // Periodic full reclaim: scrubs stale alloc-start data before
               //  the 4-bit mark id wraps (conservative-scan safety).  Only
               //  safe on quiesced blocks: claimed-since-remark blocks can
               //  hold fresh nursery objects whose rows are unmarked, and a
               //  full reclaim would hand their memory out again.
               info->reclaim<true>(&outStats);
               std::atomic_thread_fence(std::memory_order_release);
               info->mOwned = false;
               info->mZeroLock = 0;
            }
            else
            {
               // Unowned, or stale ownership from during the cycle (the
               //  owner's bump state was reset in the remark pause).
               // countRows releases mZeroLock itself - keep it held until
               //  then so a claiming allocator can never see torn state.
               info->countRows(outStats);
            }

            mConcurrentSweepList[i] = 0;
            remaining--;
         }
         if (remaining>0)
            std::this_thread::sleep_for( std::chrono::microseconds(50) );
      }

   }


   // Short stop-the-world pause publishing the swept heap: fresh free lists
   //  and memory accounting.  Every ~15th cycle it instead performs a full
   //  stop-the-world reclaim to scrub stale alloc-start data before the
   //  4-bit mark id wraps (conservative-scan safety).
   void ConcurrentPublish(BlockDataStats &ioStats, bool inWasScrub)
   {
      HX_GC_TRACY_ZONE_STW("GC publish");

      gThreadStateChangeLock->lock();
      _hx_atomic_compare_exchange((volatile int *)&hx::gPauseForCollect, 0, 0xffffffff);

      for(int i=0;i<mLocalAllocs.size();i++)
         WaitForSafe(mLocalAllocs[i]);

      sgIsCollecting = true;

      double t0 = __hxcpp_time_stamp();

      bool full = inWasScrub;

      mRowsInUse = ioStats.rowsInUse + ioStats.fraggedRows;
      size_t bytesInUse = full ? ioStats.bytesInUse : (mRowsInUse<<IMMIX_LINE_BITS);

      // Update memory targets (mirrors the classic full-collect accounting)
      size_t mem = mRowsInUse<<IMMIX_LINE_BITS;
      size_t baseMem = full ? bytesInUse : mem;
      #ifdef HXCPP_GC_DYNAMIC_SIZE
      size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, (size_t)(baseMem * profileCollectSummary.spaceFactor) );
      #else
      size_t targetFree = std::max((size_t)hx::sgMinimumFreeSpace, baseMem/100 *hx::sgTargetFreeSpacePercentage );
      #endif
      targetFree = std::min(targetFree, (size_t)sgMaximumFreeSpace );
      sWorkingMemorySize = std::max( mem + targetFree, (size_t)hx::sgMinimumWorkingMemory);

      int blockSize =  mAllBlocks.size()<<IMMIX_BLOCK_BITS;
      if (blockSize > mLargeAllocSpace)
         mLargeAllocSpace = blockSize;
      mLargeAllocForceRefresh = mLargeAllocated + mLargeAllocSpace;

      mTotalAfterLastCollect = MemUsage();

      // After a major, drift the retain estimate back to optimistic
      mGenerationalRetainEstimate += (0.2-mGenerationalRetainEstimate)*0.25;

      sgConcurrentGrowthCap = (mRowsInUse<<IMMIX_LINE_BITS) + mLargeAllocated + sgConcurrentNurseryBudget;

      size_t releasedBlocks = 0;
      if (sgHeapFactor>0)
      {
         // Early start: what this cycle used of the free list (claimed free
         //  lines) and of new blocks
         size_t claimed = (size_t)sgFreeListClaimedLines;
         size_t used = claimed>sgCycleStartClaimedLines ? (claimed-sgCycleStartClaimedLines)<<IMMIX_LINE_BITS : 0;
         used += (size_t)sgCycleGrownBlocks<<IMMIX_BLOCK_BITS;
         size_t reserve = used*2;
         size_t decayed = sgCycleReserve - sgCycleReserve/16;
         if (reserve < decayed) reserve = decayed;
         if (reserve < (size_t)4*1024*1024) reserve = (size_t)4*1024*1024;
         sgCycleReserve = reserve;

         sgHeapLive = (mRowsInUse<<IMMIX_LINE_BITS) + mLargeAllocated;
         sgHeapGoal = (size_t)(sgHeapFactor*sgHeapLive) + sgHeapMargin;

         // Give back empty block groups when the heap is well above the goal
         //  (after a burst, or a goal that went down), down to 1.25 times
         //  the goal. Only whole empty groups go: the heap does not move
         //  objects. Right after the sweep is when they are empty: the
         //  mutators have not reused them yet (the margin between 1.25 and
         //  1.5 times the goal avoids releasing and growing back in turn).
         size_t blocksGoal = sgHeapGoal>mLargeAllocated ? sgHeapGoal-mLargeAllocated : 0;
         if (sgHeapRelease && GetWorkingMemory() > blocksGoal + blocksGoal/2)
            releasedBlocks = ReleaseEmptyGroupsAbove(blocksGoal + blocksGoal/4);
      }

      HX_GC_TRACY_PLOT("GC/used (MB)", (double)MemUsage()/(1024.0*1024.0));
      HX_GC_TRACY_PLOT("GC/reserved (MB)", (double)MemReserved()/(1024.0*1024.0));

      createFreeList(true);
      RecordNurseryStart();
      if (sgConcurrentVerbose && sgHeapFactor>0)
         GCLOG("Concurrent GC: heap %.1fMB goal %.1fMB live %.1fMB reserve %.1fMB grown in cycle %.1fMB released %.1fMB waits %d\n",
               (double)GetWorkingMemory()/(1024.0*1024.0), (double)sgHeapGoal/(1024.0*1024.0), (double)sgHeapLive/(1024.0*1024.0),
               (double)sgCycleReserve/(1024.0*1024.0), (double)sgCycleGrownBlocks*IMMIX_BLOCK_SIZE/(1024.0*1024.0),
               (double)releasedBlocks*IMMIX_BLOCK_SIZE/(1024.0*1024.0), sgHeapLimitWaits);
      backgroundProcessFreeList(true);

      mAllBlocksCount   = mAllBlocks.size();
      mCurrentRowsInUse = mRowsInUse;

      #ifdef HXCPP_TELEMETRY
      __hxt_gc_end();
      #endif

      #ifdef SHOW_MEM_EVENTS
      GCLOG("Concurrent GC: cycle complete, %s in use\n", formatBytes(mem).c_str());
      #endif

      double publishMs = (__hxcpp_time_stamp()-t0)*1000.0;
      sgConcurrentLastPublishMs = publishMs;
      if (publishMs>sgConcurrentMaxPublishMs)
         sgConcurrentMaxPublishMs = publishMs;
      if (sgConcurrentVerbose)
         GCLOG("Concurrent GC publish: %.3fms%s\n", publishMs, full ? " (full scrub)" : "");

      sgIsCollecting = false;
      sgConcurrentCycleActive = 0;
      hx::gPauseForCollect = 0x00000000;

      for(int i=0;i<mLocalAllocs.size();i++)
         ReleaseFromSafe(mLocalAllocs[i]);

      gThreadStateChangeLock->unlock();
   }


   // Background thread: drives the concurrent mark phase of each cycle
   void ConcurrentCoordinatorLoop()
   {
      HX_GC_TRACY_THREAD("hxcpp gc coordinator");

      while(true)
      {
         {
            std::unique_lock<std::mutex> l(*sgConcurrentLock);
            sgConcurrentWake->wait(l, []() { return sgConcurrentCycleActive!=0; });
         }

         double cycleT0 = __hxcpp_time_stamp();
         HX_GC_TRACY_ZONE_CONCURRENT("GC concurrent cycle");

         // Concurrent mark rounds: let the worker pool drain the queue while
         //  the mutators keep running and feeding it via the write barriers
         int quietRounds = 0;
         while(true)
         {
            if (hx::sGlobalChunks.processList)
            {
               StartThreadJobs(tpjMark, MAX_GC_THREADS, true, sgConcurrentMarkThreads);
               quietRounds = 0;
               continue;
            }
            if (sgConcurrentAccelerate || ++quietRounds>=3)
               break;
            std::this_thread::sleep_for( std::chrono::microseconds(500) );
         }

         {
            double remarkT0 = __hxcpp_time_stamp();
            PROFILE_COLLECT_SUMMARY_START;
            int attempt = 1;
            while (!ConcurrentRemark(attempt>=3))
            {
               attempt++;
               // Keep draining concurrently before the next attempt
               while (hx::sGlobalChunks.processList)
                  StartThreadJobs(tpjMark, MAX_GC_THREADS, true, sgConcurrentMarkThreads);
               remarkT0 = __hxcpp_time_stamp();
            }
            PROFILE_COLLECT_SUMMARY_END;
            double now = __hxcpp_time_stamp();
            sgConcurrentLastRemarkMs = (now-remarkT0)*1000.0;
            if (sgConcurrentLastRemarkMs>sgConcurrentMaxRemarkMs)
               sgConcurrentMaxRemarkMs = sgConcurrentLastRemarkMs;

            // Sweep preparation runs with the world going again; a second,
            //  shorter pause publishes the fresh free lists.  Every ~15th
            //  cycle the sweep performs a full reclaim per block, scrubbing
            //  stale alloc-start data before the 4-bit mark id wraps.
            // A block claimed by an allocator during that sweep is skipped and
            //  scrubbed by a later one (mConcurrentScrubPending), which must
            //  also come before the wrap: hence 14 cycles and not 15.
            sgTimeToNextTableUpdate--;
            bool scrub = sgTimeToNextTableUpdate<=0;
            if (scrub)
            {
               #ifdef HXCPP_GC_MOVING
               sgTimeToNextTableUpdate = 7;
               #else
               sgTimeToNextTableUpdate = 14;
               #endif
            }

            BlockDataStats sweepStats;
            ConcurrentSweep(sweepStats, scrub);

            // Pre-zero the shadow slab for the next cycle while this one is still active,
            //  so that the cycle-start pause does not have to. Not after the publish: the
            //  next cycle may start as soon as the world resumes and fill the slab (root
            //  marks, allocate-black rows) or reallocate it, and zeroing it then would wipe
            //  live row marks or write into freed memory. Nothing reads or writes the slab
            //  between the sweep and the next cycle start.
            if (sgConcurrentShadowRows)
            {
               ZERO_MEM(sgConcurrentShadowRows, (size_t)sgConcurrentShadowCapacity * IMMIX_LINES);
               sgConcurrentShadowZeroed = true;
            }

            {
               PROFILE_COLLECT_SUMMARY_START;
               ConcurrentPublish(sweepStats, scrub);
               PROFILE_COLLECT_SUMMARY_END;
            }

            now = __hxcpp_time_stamp();
            sgConcurrentLastCycleMs = (now-cycleT0)*1000.0;
            sgConcurrentCycleCount++;
            if (sgConcurrentVerbose)
               GCLOG("Concurrent GC: cycle %d done - concurrent %.2fms, remark %.3fms (max %.3f), publish %.3fms (max %.3f), %.1fMB in use\n",
                     sgConcurrentCycleCount, sgConcurrentLastCycleMs-sgConcurrentLastRemarkMs-sgConcurrentLastPublishMs,
                     sgConcurrentLastRemarkMs, sgConcurrentMaxRemarkMs,
                     sgConcurrentLastPublishMs, sgConcurrentMaxPublishMs,
                     (double)(mRowsInUse<<IMMIX_LINE_BITS)/(1024.0*1024.0));
         }

         {
            std::lock_guard<std::mutex> l(*sgConcurrentLock);
            sgConcurrentAccelerate = false;
            sgConcurrentCycleGen++;
            sgConcurrentWake->notify_all();
         }
      }
   }

   static void SConcurrentCoordinatorLoop(void *)
   {
      sGlobalAlloc->ConcurrentCoordinatorLoop();
   }

   void ConcurrentGcEnsureCoordinator()
   {
      if (!sgConcurrentCoordinatorStarted)
      {
         sgConcurrentCoordinatorStarted = true;
         std::thread coordinator( SConcurrentCoordinatorLoop, (void *)0 );
         coordinator.detach();
      }
   }

   #endif // HXCPP_GC_CONCURRENT

   void reclaimBlocks(bool full, BlockDataStats &outStats)
   {
      if (MAX_GC_THREADS>1)
      {
         for(int i=0;i<MAX_GC_THREADS;i++)
            sThreadBlockDataStats[i].clear();
         StartThreadJobs(full ? tpjReclaimFull : tpjReclaim, mAllBlocks.size(), true);
         outStats = sThreadBlockDataStats[0];
         for(int i=1;i<MAX_GC_THREADS;i++)
            outStats.add(sThreadBlockDataStats[i]);
      }
      else
      {
         outStats.clear();
         for(int i=0;i<mAllBlocks.size();i++)
         {
            if (full)
               mAllBlocks[i]->reclaim<true>(&outStats);
            else
               mAllBlocks[i]->reclaim<false>(&outStats);
         }
      }
   }


   void countRows(BlockDataStats &outStats)
   {
      if (MAX_GC_THREADS>1)
      {
         for(int i=0;i<MAX_GC_THREADS;i++)
            sThreadBlockDataStats[i].clear();
         // Count blocks here too while the workers wake up
         BlockDataStats ownStats;
         ownStats.clear();
         StartThreadJobs(tpjCountRows, mAllBlocks.size(), false);
         CountAsync(ownStats);
         JoinThreadJobs();
         outStats = ownStats;
         for(int i=0;i<MAX_GC_THREADS;i++)
            outStats.add(sThreadBlockDataStats[i]);
      }
      else
      {
         outStats.clear();
         for(int i=0;i<mAllBlocks.size();i++)
            mAllBlocks[i]->countRows(outStats);
      }
   }


   // buils mFreeBlocks and maybe starts the async-zero process on mZeroList
   //
   // The list is ordered by mMaxHoleSize (smallest first) with a counting
   //  sort: hole sizes are whole lines, so the line count is an exact key,
   //  and this avoids an O(n log n) std::sort of thousands of blocks (each
   //  comparison two cache misses) in every minor pause. Equal keys keep the
   //  block order.
   void createFreeList(bool inSkipActiveOwned=false)
   {
      enum { KEYS = IMMIX_LINES + 1 };
      int counts[KEYS];
      memset(counts, 0, sizeof(counts));

      mFreeBlocksUnsorted.clear();
      #ifdef HXCPP_GC_CONCURRENT
      int listedLines = 0;
      #endif
      int n = mAllBlocks.size();
      mFreeBlocksUnsorted.safeReserveExtra(n);
      for(int i=0;i<n;i++)
      {
         BlockDataInfo *info = mAllBlocks[i];
         #ifdef HXCPP_GC_CONCURRENT
         // Blocks claimed since the remark pause have a live bump allocator -
         //  leave them alone until the next collect
         if (inSkipActiveOwned && info->mOwned && info->mConcurrentOwnEpoch==sgConcurrentEpoch)
            continue;
         #endif
         if (info->GetFreeRows() > 0 && info->mMaxHoleSize>256)
         {
            #ifdef HXCPP_GC_CONCURRENT
            listedLines += info->GetFreeRows();
            #endif
            info->mOwned = false;
            int key = info->mMaxHoleSize >> IMMIX_LINE_BITS;
            if (key>=KEYS)
               key = KEYS-1;
            counts[key]++;
            mFreeBlocksUnsorted.push(info);
         }
      }

      int total = mFreeBlocksUnsorted.size();
      int extra = std::max( mAllBlocks.size(), 8<<IMMIX_BLOCK_GROUP_BITS);
      mFreeBlocks.clear();
      mFreeBlocks.safeReserveExtra(total + extra);
      mFreeBlocks.setSize(total);

      // counts -> first index of each key
      int pos = 0;
      for(int k=0;k<KEYS;k++)
      {
         int c = counts[k];
         counts[k] = pos;
         pos += c;
      }

      // The first block that can hold a size slot is the first one whose key
      //  is at least the slot: where that key's run starts. This is what
      //  the per-slot scan and its downward propagation compute in the
      //  sorted path.
      for(int i=0;i<BLOCK_OFSIZE_COUNT;i++)
         mNextFreeBlockOfSize[i] = counts[i];
      #ifdef HXCPP_GC_CONCURRENT
      sgFreeListLines = listedLines;
      sgFreeListClaimedLines = 0;
      #endif

      for(int i=0;i<total;i++)
      {
         BlockDataInfo *info = mFreeBlocksUnsorted[i];
         int key = info->mMaxHoleSize >> IMMIX_LINE_BITS;
         if (key>=KEYS)
            key = KEYS-1;
         mFreeBlocks[counts[key]++] = info;
      }

      mZeroList.clear();
   }

   void backgroundProcessFreeList(bool inJit)
   {
      mZeroListQueue = 0;
      #ifdef HX_GC_ZERO_EARLY
      mZeroList.setSize(mFreeBlocks.size());
      memcpy( &mZeroList[0], &mFreeBlocks[0], mFreeBlocks.size()*sizeof(void *));

      StartThreadJobs(tpjAsyncZero, mZeroList.size(),true);
      #else
      if ( MAX_GC_THREADS>1 && mFreeBlocks.size()>4)
      {
         mZeroList.setSize(mFreeBlocks.size());
         memcpy( &mZeroList[0], &mFreeBlocks[0], mFreeBlocks.size()*sizeof(void *));

         // Only use one thread for parallel zeroing.  Try to get though the work wihout
         //  slowing down the main thread
         StartThreadJobs(inJit ? tpjAsyncZeroJit : tpjAsyncZero, mZeroList.size(), false, 1);
      }
      #endif
   }




   size_t MemLarge()
   {
      return mLargeAllocated;
   }

   size_t MemReserved()
   {
      return mLargeAllocated + (mAllBlocksCount*IMMIX_USEFUL_LINES<<IMMIX_LINE_BITS);
   }

   size_t MemCurrent()
   {
      return mLargeAllocated + (mCurrentRowsInUse<<IMMIX_LINE_BITS);
   }

   size_t MemUsage()
   {
      return mLargeAllocated + (mRowsInUse<<IMMIX_LINE_BITS);
   }

   bool IsAllBlock(BlockData *block)
   {
      if (mAllBlocks.size())
      {
         int min = 0;
         int max = mAllBlocks.size()-1;
         if (block==mAllBlocks[0]->mPtr)
            return true;
         if (block==mAllBlocks[max]->mPtr)
            return true;
         if (block>mAllBlocks[0]->mPtr && block<mAllBlocks[max]->mPtr)
         {
            while(min<max-1)
            {
               int mid = (max+min)>>1;
               if (mAllBlocks[mid]->mPtr==block)
                  return true;

               if (mAllBlocks[mid]->mPtr<block)
                  min = mid;
               else
                  max = mid;
            }
         }
      }
      return false;
   }

   // The conservative scan of the stacks looks every pointer-like word up in the large
   //  object list. A sorted copy turns that into a binary search instead of a walk of the
   //  whole list, which costs milliseconds per collect once the large objects count in the
   //  hundreds (most words of a stack are not heap pointers, and each of them walked the
   //  whole list). Built with the world stopped, right before the stacks are scanned.
   void SortLargeList()
   {
      int count = mLargeList.size();
      mLargeSorted.resize(count);
      for(int i=0;i<count;i++)
         mLargeSorted[i] = mLargeList[i] + 2;
      std::sort(mLargeSorted.begin(), mLargeSorted.end(), std::less<void *>());
      mLargeSortedValid = true;
   }

   MemType GetMemType(void *inPtr)
   {
      BlockData *block = (BlockData *)( ((size_t)inPtr) & IMMIX_BLOCK_BASE_MASK);

      bool isBlock = IsAllBlock(block);
      /*
      bool found = false;
      for(int i=0;i<mAllBlocks.size();i++)
      {
         if (mAllBlocks[i]==block)
         {
            found = true;
            break;
         }
      }
      */

      if (isBlock)
         return memBlock;

      if (mLargeSortedValid)
      {
         std::vector<void *>::const_iterator found = std::lower_bound(mLargeSorted.begin(), mLargeSorted.end(), inPtr, std::less<void *>());
         return (found!=mLargeSorted.end() && *found==inPtr) ? memLarge : memUnmanaged;
      }

      for(int i=0;i<mLargeList.size();i++)
      {
         unsigned int *blob = mLargeList[i] + 2;
         if (blob==inPtr)
            return memLarge;
      }

      return memUnmanaged;
   }


   size_t mRowsInUse;
   size_t mCurrentRowsInUse;
   size_t mLargeAllocSpace;
   size_t mLargeAllocForceRefresh;
   size_t mLargeAllocated;
   size_t mTotalAfterLastCollect;
   size_t mAllBlocksCount;
   double mGenerationalRetainEstimate;

   hx::MarkContext mMarker;

   volatile int mNextFreeBlockOfSize[BLOCK_OFSIZE_COUNT];
   volatile int mThreadJobId;

   BlockList mAllBlocks;
   BlockList mFreeBlocks;
   // createFreeList scratch: the candidate blocks before the bucket sort
   BlockList mFreeBlocksUnsorted;
   BlockList mZeroList;
   #ifdef HXCPP_GC_CONCURRENT
   // Snapshot of blocks pending concurrent sweep preparation
   BlockList mConcurrentSweepList;
   #endif
   volatile int mZeroListQueue;

   LargeList mLargeList;
   // Sorted user pointers of mLargeList, valid while the stacks are being scanned
   std::vector<void *> mLargeSorted;
   bool mLargeSortedValid;
   std::mutex mLargeListLock;
   hx::QuickVec<LocalAllocator *> mLocalAllocs;
   LocalAllocator *mLocalPool[LOCAL_POOL_SIZE];
   hx::QuickVec<unsigned int *> largeObjectRecycle;
};


#ifdef HXCPP_GC_CONCURRENT

// Ask the running concurrent cycle to finish soon and wait (gc-safely) for
//  its completion.  Used instead of a stop-the-world collect whenever one is
//  requested while a cycle is in flight.
static void ConcurrentGcWaitForCycle(bool inLocked)
{
   HX_GC_TRACY_ZONE_WAIT("GC wait for cycle");

   int gen = sgConcurrentCycleGen;
   {
      std::lock_guard<std::mutex> l(*sgConcurrentLock);
      if (!sgConcurrentCycleActive)
         return;
      sgConcurrentAccelerate = true;
      sgConcurrentWake->notify_all();
   }

   if (inLocked)
      gThreadStateChangeLock->unlock();

   // The remark pause needs this thread to be gc-safe while it waits
   hx::EnterGCFreeZone();
   {
      std::unique_lock<std::mutex> l(*sgConcurrentLock);
      sgConcurrentWake->wait(l, [gen]() { return !sgConcurrentCycleActive || sgConcurrentCycleGen!=gen; });
   }
   hx::ExitGCFreeZone();

   if (inLocked)
   {
      hx::EnterGCFreeZone();
      gThreadStateChangeLock->lock();
      hx::ExitGCFreeZoneLocked();
   }
}

#endif // HXCPP_GC_CONCURRENT



namespace hx
{

MarkChunk *MarkChunk::swapForNew()
{
   return sGlobalChunks.pushJobNoWake(this);
}



#if defined(HXCPP_GC_NURSERY) && !defined(HX_WATCH)
// Conservative stack values that may point into the nursery: sorted, and
//  resolved one block at a time, so each nursery hole is walked once
//  (GetEnclosingNurseryTypes) instead of once per value
static void MarkNurseryCandidates(hx::QuickVec<void *> &ioPtrs, hx::MarkContext *__inCtx)
{
   void **ptrs = &ioPtrs[0];
   int n = ioPtrs.size();
   std::sort(ptrs, ptrs+n);

   enum { BATCH = 256 };
   int offsets[BATCH];
   void *values[BATCH];
   AllocType types[BATCH];

   int i = 0;
   while(i<n)
   {
      BlockData *block = (BlockData *)( ((size_t)ptrs[i]) & IMMIX_BLOCK_BASE_MASK);
      BlockDataInfo *info = (*gBlockInfo)[block->mId];
      int count = 0;
      while(i<n && count<BATCH && (BlockData *)( ((size_t)ptrs[i]) & IMMIX_BLOCK_BASE_MASK)==block)
      {
         if (!count || ptrs[i]!=values[count-1])
         {
            values[count] = ptrs[i];
            offsets[count] = (int)(((size_t)ptrs[i]) & IMMIX_BLOCK_OFFSET_MASK) - (int)sizeof(int);
            count++;
         }
         i++;
      }

      info->GetEnclosingNurseryTypes(offsets, count, types);

      #ifdef HXCPP_GC_CONCURRENT
      if (sgConcurrentVerify)
      {
         // Check against the one-pointer walk
         for(int j=0;j<count;j++)
         {
            void *unused = 0;
            AllocType expected = info->GetEnclosingNurseryType(offsets[j], &unused);
            if (expected!=types[j])
            {
               if (!sgConcurrentVerifyFile) sgConcurrentVerifyFile = fopen("/tmp/cppia_gcmiss.log", "w");
               if (sgConcurrentVerifyFile && sgConcurrentVerifyCount<800)
               {
                  fprintf(sgConcurrentVerifyFile, "#%d NURSERY-TYPE %p got=%d expected=%d\n",
                      sgConcurrentVerifyCount++, values[j], (int)types[j], (int)expected);
                  fflush(sgConcurrentVerifyFile);
               }
            }
         }
      }
      #endif

      for(int j=0;j<count;j++)
      {
         if (types[j]==allocObject)
         {
            hx::MarkObjectAlloc( ((hx::Object *)values[j]), __inCtx );
            info->pin();
         }
         else if (types[j]==allocString)
         {
            void *vptr = values[j];
            HX_MARK_STRING(vptr);
            info->pin();
         }
      }
   }
}
#endif

void MarkConservative(int *inBottom, int *inTop,hx::MarkContext *__inCtx)
{
   #ifdef VERIFY_STACK_READ
   VerifyStackRead(inBottom, inTop);
   #endif

   #ifdef SHOW_MEM_EVENTS
   GCLOG("Mark conservative %p...%p (%d) [...", inBottom, inTop, (int)(inTop-inBottom) );
     #ifdef HX_WATCH
     GCLOG("\n");
     #endif
   #endif

   #ifdef HXCPP_STACK_UP
   int *start = inTop-1;
   inTop = inBottom+1;
   inBottom = start;
   #endif

   if (sizeof(int)==4 && sizeof(void *)==8)
   {
      // Can't start pointer on last integer boundary...
      inTop--;
   }

   void *prev = 0;
   void *lastPin = 0;
   #ifdef HX_WATCH
   void *lastWatch = 0;
   bool isWatch = false;
   #endif

   #ifdef HXCPP_GC_GENERATIONAL
   // If this is a generational mark, then the byte marker has not been increased.
   // Previous mark Ids are therfore from more than 1 collection ago
   bool allowPrevious = !__inCtx->isGenerational;
   #else
   const bool allowPrevious = true;
   #endif


   #if defined(HXCPP_GC_NURSERY) && !defined(HX_WATCH)
   hx::QuickVec<void *> nurseryCandidates;
   #endif
   for(int *ptr = inBottom ; ptr<inTop; ptr++)
   {
      void *vptr = *(void **)ptr;

      MemType mem;
      #ifdef HXCPP_ALIGN_ALLOC
      const size_t validObjectMask = 0x07;
      #else
      const size_t validObjectMask = 0x03;
      #endif

      if (vptr && !((size_t)vptr & validObjectMask) && vptr!=prev && vptr!=lastPin)
      {

         #ifdef PROFILE_COLLECT
         hx::localCount++;
         #endif
         MemType mem = sGlobalAlloc->GetMemType(vptr);

         #ifdef HX_WATCH
         isWatch = false;
         if (hxInWatchList(vptr) && vptr!=lastWatch)
         {
            isWatch = true;
            lastWatch = vptr;
            GCLOG("********* Watch location conservative mark %p:%d\n",vptr,mem);
         }
         #endif

         if (mem!=memUnmanaged)
         {
            if (mem==memLarge)
            {
               unsigned char &mark = ((unsigned char *)(vptr))[HX_ENDIAN_MARK_ID_BYTE];
               if (mark!=gByteMarkID)
                  mark = gByteMarkID;
            }
            else
            {
               BlockData *block = (BlockData *)( ((size_t)vptr) & IMMIX_BLOCK_BASE_MASK);
               BlockDataInfo *info = (*gBlockInfo)[block->mId];

               int pos = (int)(((size_t)vptr) & IMMIX_BLOCK_OFFSET_MASK);
               #if defined(HXCPP_GC_NURSERY) && !defined(HX_WATCH)
               // Nursery candidates are resolved together after the scan
               if (!sgCheckInternalOffset && info->IsNurseryCandidate(pos-sizeof(int)))
               {
                  nurseryCandidates.push(vptr);
                  continue;
               }
               #endif
               AllocType t = sgCheckInternalOffset ?
                     info->GetEnclosingAllocType(pos-sizeof(int),&vptr, allowPrevious):
                     info->GetAllocType(pos-sizeof(int), allowPrevious);

               #ifdef HX_WATCH
               if (!isWatch && hxInWatchList(vptr))
               {
                  isWatch = true;
                  GCLOG("********* Watch location conservative mark offset %p:%d\n",vptr,mem);
               }
               #endif


               if ( t==allocObject )
               {
                  #ifdef HX_WATCH
                  if (isWatch)
                  {
                     GCLOG(" Mark object %p (%p)\n", vptr,ptr);
                  }
                  #endif
                  hx::MarkObjectAlloc( ((hx::Object *)vptr), __inCtx );
                  lastPin = vptr;
                  info->pin();
               }
               else if (t==allocString)
               {
                  #ifdef HX_WATCH
                  if (isWatch)
                     GCLOG(" Mark string %p (%p)\n", vptr,ptr);
                  #endif
                  HX_MARK_STRING(vptr);
                  lastPin = vptr;
                  info->pin();
               }
               else if (t==allocMarked)
               {
                  #ifdef HX_WATCH
                  if (isWatch)
                     GCLOG(" pin alloced %p (%p)\n", vptr,ptr);
                  #endif
                  lastPin = vptr;
                  info->pin();
               }
               #ifdef HX_WATCH
               else // memBlock
               {
                  if (isWatch)
                  {
                     GCLOG(" missed watch %p:%d\n", vptr,t);
                     int x = info->GetAllocType(pos-sizeof(int),allowPrevious);
                     int y = info->GetEnclosingAllocType(pos-sizeof(int),&vptr,allowPrevious);
                     #ifdef HXCPP_GC_NURSERY
                     void *nptr;
                     int z = info->GetEnclosingNurseryType(pos-sizeof(int),&nptr);
                     #else
                     int z = 0;
                     #endif
                     printf("but got alloc type=%d, enclosing=%d nurs=%d o=%d\n",x,y,z,sgCheckInternalOffset);
                  }
               }
               #endif
            }
         }
         // GCLOG(" rejected %p %p %d %p %d=%d\n", ptr, vptr, !((size_t)vptr & 0x03), prev,
         // sGlobalAlloc->GetMemType(vptr) , memUnmanaged );
      }
   }

   #if defined(HXCPP_GC_NURSERY) && !defined(HX_WATCH)
   if (nurseryCandidates.size())
      MarkNurseryCandidates(nurseryCandidates, __inCtx);
   #endif

   #ifdef SHOW_MEM_EVENTS
   GCLOG("...]\n");
   #endif
}

} // namespace hx


// --- LocalAllocator -------------------------------------------------------
//
// One per thread ...

static int sFragIgnore=0;

class LocalAllocator : public hx::StackContext
{
   int            mCurrentHole;
   int            mCurrentHoles;
   HoleRange     *mCurrentRange;
   int           *mFraggedRows;

   bool           mMoreHoles;

   #ifndef HXCPP_EXPLICIT_STACK_EXTENT
   int *mTopOfStack;
   int *mBottomOfStack;
   #endif

   hx::RegisterCaptureBuffer mRegisterBuf;
   int                   mRegisterBufSize;

   #ifndef HXCPP_SINGLE_THREADED_APP
   bool            mGCFreeZone;
   HxSemaphore     mReadyForCollect;
   HxSemaphore     mCollectDone;
   #endif

   int             mID;


   // Must be called locked
   ~LocalAllocator()
   {
   }

public:
   bool            mGlobalStackLock;
   int             mStackLocks;

public:
   LocalAllocator(int *inTopOfStack=0)
   {
      Reset();

      #ifdef HXCPP_GC_GENERATIONAL
      mOldReferrers = 0;
      #endif

      AttachThread(inTopOfStack);
   }


   void AttachThread(int *inTopOfStack)
   {
      #ifndef HXCPP_EXPLICIT_STACK_EXTENT
      mTopOfStack = mBottomOfStack = inTopOfStack;
      #endif

      mRegisterBufSize = 0;
      mStackLocks = 0;
      mGlobalStackLock = false;
      #ifdef HX_WINDOWS
      mID = GetCurrentThreadId();
      #endif

      #ifdef HXCPP_GC_GENERATIONAL
      if (mOldReferrers)
      {
         GCLOG("Uncleaned referrers\n");
      }

      if (sGcMode==gcmGenerational)
         mOldReferrers = hx::sGlobalChunks.alloc();
      else
         mOldReferrers = 0;
      #endif


      // It is in the free zone - wait for 'SetTopOfStack' to activate
      #ifndef HXCPP_SINGLE_THREADED_APP
      mGCFreeZone = true;
      mReadyForCollect.Set();
      #endif
      sGlobalAlloc->AddLocal(this);
   }

   void Release()
   {
      mStackLocks = 0;

      onThreadDetach();

      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mGCFreeZone)
         EnterGCFreeZone();
      #endif

      std::lock_guard<std::recursive_mutex> lock(*gThreadStateChangeLock);

      #ifdef HX_WINDOWS
      mID = 0;
      #endif

      #ifdef HXCPP_GC_GENERATIONAL
      if (mOldReferrers)
      {
         if ( mOldReferrers->count )
            hx::sGlobalChunks.pushJob( mOldReferrers, false );
         else
            hx::sGlobalChunks.free( mOldReferrers );
         mOldReferrers = 0;
      }
      #ifdef HXCPP_GC_CONCURRENT
      if (mConcurrentDirty)
      {
         if (mConcurrentDirty->count)
            hx::ConcurrentGcPushDirtyChunk(mConcurrentDirty);
         else
            hx::sGlobalChunks.free(mConcurrentDirty);
         mConcurrentDirty = 0;
      }
      #endif
      #endif

      #ifndef HXCPP_EXPLICIT_STACK_EXTENT
      mTopOfStack = mBottomOfStack = 0;
      #endif

      sGlobalAlloc->RemoveLocalLocked(this);

      hx::tlsStackContext = 0;

      // Give up the current allocation hole before the allocator goes to
      // the pool. When a thread attaches again, the allocator is taken out
      // of the pool and added to the local allocators in two steps: a
      // collection that runs in between sees it in neither list, and would
      // leave it with a hole whose rows were reclaimed and handed to
      // another thread.
      Reset();

      if (!sGlobalAlloc->ReturnToPoolLocked(this))
         delete this;
   }

   void Reset()
   {
      allocBase = 0;
      mCurrentHole = 0;
      mCurrentHoles = 0;
      mFraggedRows = 0;
      #ifdef HXCPP_GC_NURSERY
      spaceFirst = 0;
      spaceOversize = 0;
      #else
      spaceEnd = 0;
      spaceStart = 0;
      #endif
      mMoreHoles = false;
   }

   // The main of haxe calls SetTopOfStack(top,false)
   //   via hxcpp_set_top_of_stack or HX_TOP_OF_STACK in HxcppMain.cpp/Macros.h
   // The means "register current thread indefinitely"
   // Other places may call this to ensure the the current thread is registered
   //  indefinitely (until forcefully revoked)
   //
   // Normally libraries/mains will then let this dangle.
   //
   // However after the main, on android it calls SetTopOfStack(0,true), to unregister the thread,
   // because it is likely to be the ui thread, and the remaining call will be from
   // callbacks from the render thread.
   // 
   // When threads want to attach temporarily, they will call
   // gc_set_top_of_stack(top,true)
   //  -> SetTopOfStack(top,true)
   //    do stuff...
   // gc_set_top_of_stack(0,true)
   //  -> SetTopOfStack(0,true)
   //
   //  OR
   //
   //  PushTopOfStack(top)
   //   ...
   //  PopTopOfStack
   //
   //  However, we really want the gc_set_top_of_stack(top,true) to allow recursive locks so:
   //
   //  SetTopOfStack(top,false) -> ensure global stack lock exists
   //  SetTopOfStack(top,true) -> add stack lock
   //  SetTopOfStack(0,_) -> pop stack lock. If all gone, clear global stack lock
   //

   #ifdef HXCPP_EXPLICIT_STACK_EXTENT // {

   void SetTopOfStack(int *inTop,bool inPush) { }
   void PushTopOfStack(void *inTop) { }
   void PopTopOfStack() { }
   void SetBottomOfStack(int *inBottom) { }
   void PauseForCollect() { }
   void EnterGCFreeZone() { }
   bool TryGCFreeZone() { return true; }
   bool TryExitGCFreeZone() { return false; }
   void ExitGCFreeZoneLocked() { }


   #else // } !HXCPP_EXPLICIT_STACK_EXTENT {
   void SetTopOfStack(int *inTop,bool inPush)
   {
      if (inTop)
      {
         if (!mTopOfStack)
            mTopOfStack = inTop;
         // EMSCRIPTEN the stack grows upwards - not wasm.
         // It could be that the main routine was called from deep with in the stack,
         //  then some callback was called from a higher location on the stack
         #ifdef HXCPP_STACK_UP
         else if (inTop < mTopOfStack)
            mTopOfStack = inTop;
         #else
         else if (inTop > mTopOfStack)
            mTopOfStack = inTop;
         #endif

         if (inPush)
            mStackLocks++;
         else
            mGlobalStackLock = true;

         #ifndef HXCPP_SINGLE_THREADED_APP
         if (mGCFreeZone)
            ExitGCFreeZone();
         #endif
      }
      else
      {
         if (mStackLocks>0)
            mStackLocks--;
         else
            mGlobalStackLock = false;

         if (!mStackLocks && !mGlobalStackLock)
         {
            Release();
         }
      }

      #ifdef VerifyStackRead
      VerifyStackRead(mBottomOfStack, mTopOfStack)
      #endif
   }


   void PushTopOfStack(void *inTop)
   {
      SetTopOfStack((int *)inTop,true);
   }


   void PopTopOfStack()
   {
      mStackLocks--;
      if (mStackLocks<=0 && !mGlobalStackLock)
      {
         Release();
      }
   }



   void SetBottomOfStack(int *inBottom)
   {
      mBottomOfStack = inBottom;
      #ifdef VerifyStackRead
      VerifyStackRead(mBottomOfStack, mTopOfStack)
      #endif
   }


   void PauseForCollect()
   {
      HX_GC_TRACY_ZONE_WAIT("GC pause");
      #ifndef HXCPP_SINGLE_THREADED_APP
      volatile int dummy = 1;
      mBottomOfStack = (int *)&dummy;
      CAPTURE_REGS;
      #ifdef VerifyStackRead
      VerifyStackRead(mBottomOfStack, mTopOfStack)
      #endif

      if (sgIsCollecting)
         CriticalGCError("Bad Allocation while collecting - from finalizer?");

      mReadyForCollect.Set();
      mCollectDone.Wait();
      #endif
   }

   void EnterGCFreeZone()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      volatile int dummy = 1;
      mBottomOfStack = (int *)&dummy;
      if (mTopOfStack)
      {
         CAPTURE_REGS;
      }
      #ifdef VerifyStackRead
      VerifyStackRead(mBottomOfStack, mTopOfStack)
      #endif

      // The stack extent and the registers captured above are read by the
      //  collecting thread as soon as it sees the flag
      std::atomic_thread_fence(std::memory_order_release);
      mGCFreeZone = true;
      mReadyForCollect.Set();
      #endif
   }

   bool TryGCFreeZone()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (mGCFreeZone)
         return false;
      EnterGCFreeZone();
      #endif
      return true;
   }

   bool TryExitGCFreeZone()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mGCFreeZone)
         return false;
      ExitGCFreeZone();
      return true;
      #endif
      return false;
   }


   void ExitGCFreeZone()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mGCFreeZone)
         CriticalGCError("GCFree Zone mismatch");

      std::lock_guard<std::recursive_mutex> lock(*gThreadStateChangeLock);
      mReadyForCollect.Reset();
      mGCFreeZone = false;
      #endif
   }
        // For when we already hold the lock
   void ExitGCFreeZoneLocked()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      mReadyForCollect.Reset();
      mGCFreeZone = false;
      #endif
   }



   // Called by the collecting thread to make sure this allocator is paused.
   // The collecting thread has the lock, and will not be releasing it until
   //  it has finished the collect.
   //
   //  The mGCFreeZone is set without a lock in the EnterGCFreeZone code, and then
   //   mReadyForCollect is set.  So it is possible the mGCFreeZone check may or may not
   //   trigger.  If this call happens first, mGCFreeZone will be zero, and mReadyForCollect
   //   will wait.  By this time mGCFreeZone will be set and the next call not check
   //   mReadyForCollect again.  If this one happens later, it is possible mReadyForCollect
   //   will not be waited on. mReadyForCollect will be cleared when the zone is left.
   //
   //  The mMoreHoles/spaceOversize/spaceEnd get zeroed without a lock.  The timing should
   //   not be critical since the allocation code shold expect that these are volatile.
   //   If the allocation works, all is good.  If it fails then the collection will happed soon.
   #if defined(__has_feature)
     #if __has_feature(thread_sanitizer)
      __attribute__((no_sanitize("thread")))
     #endif
   #endif
   void WaitForSafe()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mGCFreeZone)
      {
         // Cause allocation routines to fail ...
         mMoreHoles = false;
         #ifdef HXCPP_GC_NURSERY
         spaceOversize = 0;
         #else
         spaceEnd = 0;
         #endif
         mReadyForCollect.Wait();
      }
      else
      {
         // See EnterGCFreeZone
         std::atomic_thread_fence(std::memory_order_acquire);
      }
      #endif
   }

   void ReleaseFromSafe()
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mGCFreeZone)
         mCollectDone.Set();
      #endif
   }

   #endif // }  HXCPP_EXPLICIT_STACK_EXTENT


   void SetupStackAndCollect(bool inMajor, bool inForceCompact, bool inLocked=false,bool inFreeIsFragged=false)
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
        #if HXCPP_DEBUG
        if (mGCFreeZone)
           CriticalGCError("Collecting from a GC-free thread");
        #endif
      #endif

      #ifndef HXCPP_EXPLICIT_STACK_EXTENT
      volatile int dummy = 1;
      mBottomOfStack = (int *)&dummy;

      CAPTURE_REGS;

      if (!mTopOfStack)
         mTopOfStack = mBottomOfStack;

      // EMSCRIPTEN the stack grows upwards
      #ifdef HXCPP_STACK_UP
      if (mBottomOfStack < mTopOfStack)
         mTopOfStack = mBottomOfStack;
      #else
      if (mBottomOfStack > mTopOfStack)
         mTopOfStack = mBottomOfStack;
      #endif

      #ifdef VerifyStackRead
      VerifyStackRead(mBottomOfStack, mTopOfStack)
      #endif

      #endif


      sGlobalAlloc->Collect(inMajor, inForceCompact, inLocked, inFreeIsFragged);
   }



   void ExpandAlloc(int &ioSize)
   {
      #ifdef HXCPP_ALIGN_ALLOC
      // Do nothing here - aligning to the end of the row will bump the
      // next allocation, so it's not clear if its a good idea.
      #else
         #ifdef HXCPP_GC_NURSERY
         int spaceStart = spaceFirst - allocBase - 4;
         int spaceEnd = spaceOversize - allocBase - 4;
         #endif

         int size = ioSize + sizeof(int);
         int end = spaceStart + size;
         if (end <= spaceEnd)
         {
            int linePad = IMMIX_LINE_LEN - (end & (IMMIX_LINE_LEN-1));
            if (linePad>0 && linePad<=64)
               ioSize += linePad;
         }
      #endif
   }


   void *CallAlloc(int inSize,unsigned int inObjectFlags)
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      #if HXCPP_DEBUG
      if (mGCFreeZone)
         CriticalGCError("Allocating from a GC-free thread");
      #endif
      if (hx::gPauseForCollect)
         PauseForCollect();
      #endif

      if (inSize==0)
         return hx::emptyAlloc;

      #if defined(HXCPP_VISIT_ALLOCS) && (defined(HXCPP_M64)||defined(HXCPP_ARM64))
      // Make sure we can fit a relocation pointer
      int allocSize = sizeof(int) + std::max(8,inSize);
      #else
      int allocSize = sizeof(int) + inSize;
      #endif

      #if HXCPP_GC_DEBUG_LEVEL>0
      if (inSize & 3) DebuggerTrap();
      #endif

      while(1)
      {
         #ifdef HXCPP_GC_NURSERY
            unsigned char *buffer = spaceFirst;
            #ifdef HXCPP_ALIGN_ALLOC
            if ((size_t)buffer & 0x4 )
               buffer += 4;
            #endif
            unsigned char *end = buffer + allocSize;

            if ( end <= spaceOversize )
            {
               spaceFirst = end;

               int size = allocSize - 4;
               #ifdef HXCPP_GC_CONCURRENT
               if (hx::gConcurrentGcMarkActive)
                  hx::ConcurrentGcAllocBlackHeader(this, buffer, size,
                        (inObjectFlags & IMMIX_ALLOC_IS_CONTAINER)!=0);
               else
               #endif
               ((unsigned int *)buffer)[-1] = size | inObjectFlags;

               #if defined(HXCPP_GC_CHECK_POINTER) && defined(HXCPP_GC_DEBUG_ALWAYS_MOVE)
               hx::GCOnNewPointer(buffer);
               #endif

               return buffer;
            }
            // spaceOversize might have been set to zero for quick-termination of alloc.
            unsigned char *s = spaceOversize;
            if (s>spaceFirst && mFraggedRows)
               *mFraggedRows += (s - spaceFirst)>>IMMIX_LINE_BITS;
         #else
            #ifdef HXCPP_ALIGN_ALLOC
            if (!((size_t)spaceStart & 0x4 ))
               spaceStart += 4;
            #endif

            int end = spaceStart + allocSize;
            if (end <= spaceEnd)
            {
               unsigned int *buffer = (unsigned int *)(allocBase + spaceStart);

               int startRow = spaceStart>>IMMIX_LINE_BITS;
               allocStartFlags[ startRow ] |= hx::gImmixStartFlag[spaceStart &127];

               int endRow = (end+(IMMIX_LINE_LEN-1))>>IMMIX_LINE_BITS;

               *buffer++ = inObjectFlags | hx::gMarkID |
                     (inSize<<IMMIX_ALLOC_SIZE_SHIFT) | (endRow-startRow);

               spaceStart = end;

               #if defined(HXCPP_GC_CHECK_POINTER) && defined(HXCPP_GC_DEBUG_ALWAYS_MOVE)
               hx::GCOnNewPointer(buffer);
               #endif

               #ifdef HXCPP_TELEMETRY
               __hxt_gc_alloc(buffer, inSize);
               #endif

               return buffer;
            }
            if (mFraggedRows)
            {
               int frag = spaceEnd-spaceStart;
               if (frag>0)
                  *mFraggedRows += frag>>IMMIX_LINE_BITS;
            }
         #endif


         if (mMoreHoles)
         {
            #ifdef HXCPP_GC_NURSERY
            spaceFirst = allocBase + mCurrentRange[mCurrentHole].start + sizeof(int);
            spaceOversize = spaceFirst + mCurrentRange[mCurrentHole].length;
            sgAllocationVolume += mCurrentRange[mCurrentHole].length;
            #else
            spaceStart = mCurrentRange[mCurrentHole].start;
            spaceEnd = spaceStart + mCurrentRange[mCurrentHole].length;
            #endif
            mCurrentHole++;
            mMoreHoles = mCurrentHole<mCurrentHoles;

         }
         else
         {
            // For opmtimized windows 64 builds, this dummy var technique does not
            //  quite work, since the compiler might recycle one of the earlier stack
            //  slots, and place dummy behind the stack values we are actually trying to
            //  capture.  Moving the dummy into the GetFreeBlock seems to have fixed this.
            //  Not 100% sure this is the best answer, but it is working.
            //volatile int dummy = 1;
            //mBottomOfStack = (int *)&dummy;
            //CAPTURE_REGS;

            BlockDataInfo *info = sGlobalAlloc->GetFreeBlock(allocSize,this);

            allocBase = (unsigned char *)info->mPtr;
            mCurrentRange = info->mRanges;
            allocStartFlags = info->allocStart;
            mCurrentHoles = info->mHoles;
            mFraggedRows = &info->mFraggedRows;
            #ifdef HXCPP_GC_NURSERY
            spaceFirst = allocBase + mCurrentRange->start + sizeof(int);
            spaceOversize = spaceFirst + mCurrentRange->length;
            sgAllocationVolume += mCurrentRange->length;
            #else
            spaceStart = mCurrentRange->start;
            spaceEnd = spaceStart + mCurrentRange->length;
            #endif
            mCurrentHole = 1;
            mMoreHoles = mCurrentHole<mCurrentHoles;
         }

         // Other thread may have started collect, in which case we may just
         //  overwritted the 'mMoreHoles' and 'spaceEnd' termination attempt
         if (hx::gPauseForCollect)
         {
            mMoreHoles = 0;
            #ifdef HXCPP_GC_NURSERY
            spaceOversize = 0;
            #else
            spaceEnd = 0;
            #endif
         }
      }
      return 0;
   }

   #ifdef HXCPP_VISIT_ALLOCS
   void Visit(hx::VisitContext *__inCtx)
   {
      #ifdef HXCPP_COMBINE_STRINGS
      if (stringSet)
      {
         __inCtx->visitObject( (hx::Object **)&stringSet);
      }
      #endif
   }
   #endif


   void Mark(hx::MarkContext *__inCtx)
   {
      #ifndef HXCPP_SINGLE_THREADED_APP
      if (!mTopOfStack)
      {
         Reset();
         return;
      }
      #endif

      #ifdef SHOW_MEM_EVENTS
      //int here = 0;
      //GCLOG("=========== Mark Stack ==================== %p ... %p (%p)\n",mBottomOfStack,mTopOfStack,&here);
      #endif

      #ifdef HXCPP_DEBUG
         MarkPushClass("Stack",__inCtx);
         MarkSetMember("Stack",__inCtx);

         #ifdef HXCPP_EXPLICIT_STACK_EXTENT
           hx::MarkConservative( (int *)emscripten_stack_get_current(),(int *)emscripten_stack_get_base(), __inCtx);
         #else
         if (mTopOfStack && mBottomOfStack)
            hx::MarkConservative(mBottomOfStack, mTopOfStack , __inCtx);
         #endif

         #ifdef HXCPP_SCRIPTABLE
            MarkSetMember("ScriptStack",__inCtx);
            hx::MarkConservative((int *)(stack), (int *)(pointer),__inCtx);
         #endif
         MarkSetMember("Registers",__inCtx);
         hx::MarkConservative(CAPTURE_REG_START, CAPTURE_REG_END, __inCtx);


         MarkPopClass(__inCtx);
      #else

         #ifdef HXCPP_EXPLICIT_STACK_EXTENT
           hx::MarkConservative( (int *)emscripten_stack_get_current(), (int *) emscripten_stack_get_base(), __inCtx);
         #else
            if (mTopOfStack && mBottomOfStack)
               hx::MarkConservative(mBottomOfStack, mTopOfStack , __inCtx);
            hx::MarkConservative(CAPTURE_REG_START, CAPTURE_REG_END, __inCtx);
         #endif

         #ifdef HXCPP_SCRIPTABLE
            hx::MarkConservative((int *)(stack), (int *)(pointer),__inCtx);
         #endif
      #endif

      #ifdef HXCPP_COMBINE_STRINGS
         if (stringSet)
            MarkMember( *(hx::Object **)&stringSet, __inCtx);
      #endif

      Reset();

   }

};




inline LocalAllocator *GetLocalAlloc(bool inAllowEmpty=false)
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *result = (LocalAllocator *)(hx::ImmixAllocator *)hx::tlsStackContext;
      if (!result && !inAllowEmpty)
         hx::BadImmixAlloc();

      return result;
   #else
      return (LocalAllocator *)hx::gMainThreadContext;
   #endif
}

#ifndef HXCPP_SINGLE_THREADED_APP
void WaitForSafe(LocalAllocator *inAlloc)
{
   inAlloc->WaitForSafe();
}

void ReleaseFromSafe(LocalAllocator *inAlloc)
{
   inAlloc->ReleaseFromSafe();
}
#endif

void MarkLocalAlloc(LocalAllocator *inAlloc,hx::MarkContext *__inCtx)
{
   inAlloc->Mark(__inCtx);
}

void ClearPooledAlloc(LocalAllocator *inAlloc)
{
   inAlloc->Reset();
}

#ifdef HXCPP_VISIT_ALLOCS
void VisitLocalAlloc(LocalAllocator *inAlloc,hx::VisitContext *__inCtx)
{
   inAlloc->Visit(__inCtx);
}
#endif



void CollectFromThisThread(bool inMajor,bool inForceCompact)
{
   LocalAllocator *la = GetLocalAlloc();
   la->SetupStackAndCollect(inMajor,inForceCompact);
}

namespace hx
{

void *ImmixAllocator::CallAlloc(int inSize,unsigned int inObjectFlags)
{
   return reinterpret_cast<LocalAllocator *>(this)->CallAlloc(inSize, inObjectFlags);
}



void PauseForCollect()
{
   GetLocalAlloc()->PauseForCollect();
}



void EnterGCFreeZone()
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *tla = GetLocalAlloc();
      tla->EnterGCFreeZone();
   #endif
}


bool TryGCFreeZone()
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *tla = GetLocalAlloc();
      return tla->TryGCFreeZone();
   #else
      return false;
   #endif
}

bool TryExitGCFreeZone()
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *tla = GetLocalAlloc(true);
      if (!tla)
         return 0;
      bool left = tla->TryExitGCFreeZone();
      return left;
   #else
      return false;
   #endif
}


void ExitGCFreeZone()
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *tla = GetLocalAlloc();
      tla->ExitGCFreeZone();
   #endif
}

void ExitGCFreeZoneLocked()
{
   #ifndef HXCPP_SINGLE_THREADED_APP
      LocalAllocator *tla = GetLocalAlloc();
      tla->ExitGCFreeZoneLocked();
   #endif
}

void InitAlloc()
{
   for(int i=0;i<IMMIX_LINE_LEN;i++)
      gImmixStartFlag[i] = 1<<( i>>2 ) ;

   hx::CommonInitAlloc();
   sgAllocInit = true;

   #ifdef HXCPP_GC_CONCURRENT
   sgConcurrentLock = new std::mutex();
   sgConcurrentWake = new std::condition_variable();
   // Compile-time opt-in for verbose cycle logging: environment variables
   // are impractical on some platforms (e.g. android apps), so allow
   // `-D HXCPP_GC_CONCURRENT_VERBOSE` to enable it at build time too
   #ifdef HXCPP_GC_CONCURRENT_VERBOSE
   sgConcurrentVerbose = true;
   #endif
   // Compile-time tuning (same clamps as the environment variables below,
   // which still take precedence at runtime when available)
   #ifdef HXCPP_GC_CONCURRENT_MARK_THREADS
   if (HXCPP_GC_CONCURRENT_MARK_THREADS>0 && HXCPP_GC_CONCURRENT_MARK_THREADS<=MAX_GC_THREADS)
      sgConcurrentMarkThreads = HXCPP_GC_CONCURRENT_MARK_THREADS;
   #endif
   #ifdef HXCPP_GC_CONCURRENT_TRIGGER
   if (HXCPP_GC_CONCURRENT_TRIGGER>0.1 && HXCPP_GC_CONCURRENT_TRIGGER<0.95)
      sgConcurrentTriggerRatio = HXCPP_GC_CONCURRENT_TRIGGER;
   #endif
   #ifdef HXCPP_GC_CONCURRENT_HEAP_FACTOR
   if (HXCPP_GC_CONCURRENT_HEAP_FACTOR>=0 && HXCPP_GC_CONCURRENT_HEAP_FACTOR<100)
      sgHeapFactor = HXCPP_GC_CONCURRENT_HEAP_FACTOR;
   #endif
   #ifdef HXCPP_GC_CONCURRENT_HEAP_MARGIN_MB
   if (HXCPP_GC_CONCURRENT_HEAP_MARGIN_MB>=0 && HXCPP_GC_CONCURRENT_HEAP_MARGIN_MB<65536)
      sgHeapMargin = (size_t)(HXCPP_GC_CONCURRENT_HEAP_MARGIN_MB)*1024*1024;
   #endif
   #ifdef HXCPP_GC_CONCURRENT_NURSERY_MB
   if (HXCPP_GC_CONCURRENT_NURSERY_MB>0 && HXCPP_GC_CONCURRENT_NURSERY_MB<4096)
      sgConcurrentNurseryBudget = (size_t)(HXCPP_GC_CONCURRENT_NURSERY_MB)*1024*1024;
   #endif
   #ifdef HXCPP_GC_CONCURRENT_REMARK_BUDGET_MS
   if (HXCPP_GC_CONCURRENT_REMARK_BUDGET_MS>=0.5 && HXCPP_GC_CONCURRENT_REMARK_BUDGET_MS<1000)
      sgConcurrentRemarkBudgetMs = HXCPP_GC_CONCURRENT_REMARK_BUDGET_MS;
   #endif
   #if !defined(HX_WINRT) && !defined(__SNC__) && !defined(__ORBIS__)
   if (const char *threads = getenv("HXCPP_GC_CONCURRENT_MARK_THREADS"))
   {
      int t = atoi(threads);
      if (t>0 && t<=MAX_GC_THREADS)
         sgConcurrentMarkThreads = t;
   }
   if (const char *trigger = getenv("HXCPP_GC_CONCURRENT_TRIGGER"))
   {
      double ratio = atof(trigger);
      if (ratio>0.1 && ratio<0.95)
         sgConcurrentTriggerRatio = ratio;
   }
   if (getenv("HXCPP_GC_CONCURRENT_VERBOSE"))
      sgConcurrentVerbose = true;
   if (getenv("HXCPP_GC_CONCURRENT_VERIFY"))
      sgConcurrentVerify = true;
   if (const char *factor = getenv("HXCPP_GC_CONCURRENT_HEAP_FACTOR"))
   {
      double f = atof(factor);
      if (f>=0 && f<100)
         sgHeapFactor = f;
   }
   if (const char *margin = getenv("HXCPP_GC_CONCURRENT_HEAP_MARGIN_MB"))
   {
      int mb = atoi(margin);
      if (mb>=0 && mb<65536)
         sgHeapMargin = (size_t)mb*1024*1024;
   }
   if (const char *release = getenv("HXCPP_GC_CONCURRENT_HEAP_RELEASE"))
      sgHeapRelease = atoi(release)!=0;
   if (const char *nursery = getenv("HXCPP_GC_CONCURRENT_NURSERY_MB"))
   {
      int mb = atoi(nursery);
      if (mb>0 && mb<4096)
         sgConcurrentNurseryBudget = (size_t)mb*1024*1024;
   }
   if (const char *budget = getenv("HXCPP_GC_CONCURRENT_REMARK_BUDGET_MS"))
   {
      double ms = atof(budget);
      if (ms>=0.5 && ms<1000)
         sgConcurrentRemarkBudgetMs = ms;
   }
   #endif
   #endif

   sGlobalAlloc = new GlobalAllocator();
   sgFinalizers = new FinalizerList();
   sFinalizerLock = new std::mutex();
   sGCRootLock = new std::mutex();
   hx::Object tmp;
   void **stack = *(void ***)(&tmp);
   sgObject_root = stack[0];

   //GCLOG("__root pointer %p\n", sgObject_root);
   gMainThreadContext =  new LocalAllocator();

   tlsStackContext = gMainThreadContext;

   ExitGCFreeZone();

   // Setup main thread ...
   hx::thread::Thread_obj::current();

   gMainThreadContext->onThreadAttach();
}


void GCPrepareMultiThreaded()
{
   #ifdef HXCPP_SINGLE_THREADED_APP
   CriticalGCError("GCPrepareMultiThreaded called with HXCPP_SINGLE_THREADED_APP");
   #endif
}



void SetTopOfStack(int *inTop,bool inForce)
{
   bool threadAttached = false;
   if (inTop)
   {
      if (!sgAllocInit)
         InitAlloc();
      else
      {
         if (tlsStackContext==0)
         {
            GCPrepareMultiThreaded();
            RegisterCurrentThread(inTop);
            threadAttached = true;
         }
      }
   }

   LocalAllocator *tla = (LocalAllocator *)(hx::ImmixAllocator *)tlsStackContext;

   if (tla)
   {
      tla->SetTopOfStack(inTop,inForce);
      if (threadAttached)
         tla->onThreadAttach();
   }
}


void *InternalNew(int inSize,bool inIsObject)
{
   // HX_STACK_FRAME("GC", "new", 0, "GC::new", __FILE__, __LINE__, 0)

   #ifdef HXCPP_DEBUG
   if (sgSpamCollects && sgAllocsSinceLastSpam>=sgSpamCollects)
   {
      //GCLOG("InternalNew spam\n");
      CollectFromThisThread(false,false);
   }
   _hx_atomic_add(&sgAllocsSinceLastSpam, 1);
   #endif

   // A class instance (cppia scriptable classes and closures come here) is a block
   //  object up to the largest size a block header can hold, like a compiled class
   //  (ImmixAllocator::alloc never makes a large alloc). The marker only traces
   //  block objects: as a large alloc, its fields would never be marked.
   if (inSize>=IMMIX_LARGE_OBJ_SIZE && !(inIsObject && inSize<=IMMIX_MAX_BLOCK_OBJ_SIZE))
   {
      void *result = sGlobalAlloc->AllocLarge(inSize, true);
      return result;
   }
   else
   {
      LocalAllocator *tla = GetLocalAlloc();

      if (inIsObject)
      {
         void* result = tla->CallAlloc(inSize,IMMIX_ALLOC_IS_CONTAINER);
         return result;
      }
      else
      {
         #if defined(HXCPP_GC_MOVING) && defined(HXCPP_M64)
         if (inSize<8)
            return tla->CallAlloc(8,0);
         #endif

         void* result = tla->CallAlloc( (inSize+3)&~3,0);
         return result;
      }
   }
}


// Force global collection - should only be called from 1 thread.
int InternalCollect(bool inMajor,bool inCompact)
{
   if (!sgAllocInit)
       return 0;

   #ifdef HXCPP_GC_CONCURRENT
   // Give explicit collects synchronous semantics: if a concurrent cycle is
   //  (or gets) started, wait for it to complete before returning
   if (sgConcurrentCycleActive)
      ConcurrentGcWaitForCycle(false);
   GetLocalAlloc()->SetupStackAndCollect(inMajor, inCompact);
   if (sgConcurrentCycleActive)
      ConcurrentGcWaitForCycle(false);
   #else
   GetLocalAlloc()->SetupStackAndCollect(inMajor, inCompact);
   #endif

   return sGlobalAlloc->MemUsage();
}

inline unsigned int ObjectSize(void *inData)
{
   unsigned int header = ((unsigned int *)(inData))[-1];

   return (header & IMMIX_ALLOC_ROW_COUNT) ?
            ( (header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT) :
             ((unsigned int *)(inData))[-2];
}


unsigned int ObjectSizeSafe(void *inData)
{
   unsigned int header = ((unsigned int *)(inData))[-1];
   if (header & HX_GC_CONST_ALLOC_BIT)
      return 0;

   #ifdef HXCPP_GC_NURSERY
   if (!(header & 0xff000000))
   {
      // Small object
      if (header & 0x00ffffff)
         return header & 0x0000ffff;
      // Large object
   }
   #endif


   return (header & IMMIX_ALLOC_ROW_COUNT) ?
            ( (header & IMMIX_ALLOC_SIZE_MASK) >> IMMIX_ALLOC_SIZE_SHIFT) :
             ((unsigned int *)(inData))[-2];
}

void GCChangeManagedMemory(int inDelta, const char *inWhy)
{
   sGlobalAlloc->onMemoryChange(inDelta, inWhy);
}

void InternalReleaseMem(void *inMem)
{
   if (inMem)
   {
      #ifdef HXCPP_GC_CONCURRENT
      // The concurrent marker may still be looking at this memory through a
      //  stale reference - let the remark sweep release it instead
      if (hx::gConcurrentGcMarkActive)
         return;
      #endif
      unsigned int s = ObjectSizeSafe(inMem);
      if (s>=IMMIX_LARGE_OBJ_SIZE)
      {
         //Can release asap
         sGlobalAlloc->FreeLarge(inMem);
      }
   }
}



void *InternalRealloc(int inFromSize, void *inData,int inSize, bool inExpand)
{
   if (inData==0 || inFromSize==0)
   {
      if (inData)
         InternalReleaseMem(inData);
      return hx::InternalNew(inSize,false);
   }

   // HX_STACK_FRAME("GC", "realloc", 0, "GC::relloc", __FILE__ , __LINE__, 0)

   #ifdef HXCPP_DEBUG
   if (sgSpamCollects && sgAllocsSinceLastSpam>=sgSpamCollects)
   {
      //GCLOG("InternalNew spam\n");
      CollectFromThisThread(false,false);
   }
   _hx_atomic_add(&sgAllocsSinceLastSpam, 1);
   #endif

   void *new_data = 0;
   if (inSize==0)
   {
      new_data = hx::emptyAlloc;
   }
   else if (inSize>=IMMIX_LARGE_OBJ_SIZE)
   {
      new_data = sGlobalAlloc->AllocLarge(inSize, false);
      if (inSize>inFromSize)
         ZERO_MEM((char *)new_data + inFromSize,inSize-inFromSize);
   }
   else
   {
      LocalAllocator *tla = GetLocalAlloc();

      #if defined(HXCPP_GC_MOVING) && defined(HXCPP_M64)
      if (inSize<8)
          new_data =  tla->CallAlloc(8,0);
      else
      #endif
      {
         inSize = (inSize+3) & ~3;
         if (inExpand)
            tla->ExpandAlloc(inSize);

         new_data = tla->CallAlloc(inSize,0);
      }
   }


#ifdef HXCPP_TELEMETRY
   //printf(" -- reallocating %018x to %018x, size from %d to %d\n", inData, new_data, s, inSize);
   __hxt_gc_realloc(inData, new_data, inSize);
#endif

   int min_size = inFromSize < inSize ? inFromSize : inSize;

   if (min_size)
      memcpy(new_data, inData, min_size );

   #ifdef HXCPP_GC_CONCURRENT
   // The caller publishes the new buffer with a plain store: its content must
   //  be visible first, or a racing marker could read what a recycled large
   //  allocation held before the copy
   if (hx::gConcurrentGcMarkActive)
      std::atomic_thread_fence(std::memory_order_release);
   #endif

   InternalReleaseMem(inData);

   return new_data;
}

#ifdef HXCPP_GC_GENERATIONAL
void NewMarkedObject(hx::Object *inPtr)
{
   HX_OBJ_WB_PESSIMISTIC_GET(inPtr);
}
#endif

void RegisterCurrentThread(void *inTopOfStack)
{
   // Create a local-alloc
   LocalAllocator *local = sGlobalAlloc->GetPooledAllocator();
   if (!local)
   {
      local = new LocalAllocator((int *)inTopOfStack);
   }
   else
   {
      local->AttachThread((int *)inTopOfStack);
   }

   tlsStackContext = local;
   #ifdef HXCPP_SCRIPTABLE
   local->byteMarkId = hx::gByteMarkID;
   #endif
}

void UnregisterCurrentThread()
{
   LocalAllocator *local = (LocalAllocator *)(hx::ImmixAllocator *)tlsStackContext;
   local->Release();
}

void RegisterVTableOffset(int inOffset)
{
   if (inOffset>sgCheckInternalOffset)
   {
      sgCheckInternalOffset = inOffset;
      sgCheckInternalOffsetRows = 1 + (inOffset>>IMMIX_LINE_BITS);
   }
}

void PushTopOfStack(void *inTop)
{
   bool threadAttached = false;
   if (!sgAllocInit)
      InitAlloc();
   else
   {
      if (tlsStackContext==0)
      {
         GCPrepareMultiThreaded();
         RegisterCurrentThread(inTop);
         threadAttached = true;
      }
   }
 
   LocalAllocator *tla = GetLocalAlloc();
   tla->PushTopOfStack(inTop);
   if (threadAttached)
      tla->onThreadAttach();
}

void PopTopOfStack()
{
   LocalAllocator *tla = GetLocalAlloc();
   tla->PopTopOfStack();
}

int GcGetThreadAttachedCount()
{
   LocalAllocator *tla = GetLocalAlloc(true);
   if (!tla)
      return 0;
   return tla->mStackLocks + (tla->mGlobalStackLock ? 1 : 0);
}


#ifdef HXCPP_VISIT_ALLOCS
class GcFreezer : public hx::VisitContext
{
public:
   void visitObject(hx::Object **ioPtr)
   {
      hx::Object *obj = *ioPtr;
      if (!obj || IsConstAlloc(obj))
         return;

      unsigned int s = ObjectSize(obj);
      void *result = InternalCreateConstBuffer(obj,s,false);
      //printf(" Freeze %d\n", s);
      *ioPtr = (hx::Object *)result;
      (*ioPtr)->__Visit(this);
   }

   void visitAlloc(void **ioPtr)
   {
      void *data = *ioPtr;
      if (!data || IsConstAlloc(data))
         return;
      unsigned int s = ObjectSize(data);
      //printf(" Freeze %d\n", s);
      void *result = InternalCreateConstBuffer(data,s,false);
      *ioPtr = result;
   }
};
#endif


} // end namespace hx


Dynamic _hx_gc_freeze(Dynamic inObject)
{
#ifdef HXCPP_VISIT_ALLOCS
   hx::GcFreezer freezer;
   hx::Object *base = inObject.mPtr;
   freezer.visitObject(&base);
   return base;
#else
   return inObject;
#endif
}



void __hxcpp_spam_collects(int inEveryNCalls)
{
   #ifdef HXCPP_DEBUG
   sgSpamCollects = inEveryNCalls;
   #else
   GCLOG("Spam collects only available on debug versions\n");
   #endif
}

int __hxcpp_gc_trace(hx::Class inClass,bool inPrint)
{
    #if  !defined(HXCPP_DEBUG)
       #ifdef ANDROID
       __android_log_print(ANDROID_LOG_ERROR, "hxcpp", "GC trace not enabled in release build.");
       #elif defined(HX_WINRT)
       WINRT_LOG("GC trace not enabled in release build.");
       #else
       printf("WARNING : GC trace not enabled in release build.\n");
       #endif
       return 0;
    #else
       gCollectTrace = inClass.GetPtr();
       gCollectTraceCount = 0;
       gCollectTraceDoPrint = inPrint;
       hx::InternalCollect(false,false);
       gCollectTrace = 0;
       return gCollectTraceCount;
    #endif
}

int   __hxcpp_gc_large_bytes()
{
   return sGlobalAlloc->MemLarge();
}

int   __hxcpp_gc_reserved_bytes()
{
   return sGlobalAlloc->MemReserved();
}

double __hxcpp_gc_mem_info(int inWhich)
{
   switch(inWhich)
   {
      #ifdef HXCPP_GC_CONCURRENT
      // Extended queries for the concurrent collector
      case 100: return (double)sgConcurrentCycleCount;
      case 101: return sgConcurrentLastRemarkMs;
      case 102: return sgConcurrentMaxRemarkMs;
      case 103: return sgConcurrentLastCycleMs;
      case 104: return sgConcurrentCycleActive ? 1.0 : 0.0;
      case 105: return sgConcurrentLastPublishMs;
      case 106: return sgConcurrentMaxPublishMs;
      case 107: return sgMinorPauseCount;
      case 108: return sgMinorLastMs;
      case 109: return sgMinorMaxMs;
      case 110: return sgMinorTotalMs;
      case 111: return sgMinorStopMs;
      case 112: return sgMinorMarkMs;
      case 113: return sgMinorSweepPrepMs;
      case 114: return sgMinorCycleStartMs;
      case 115: return sgFullPauseCount;
      case 116: return sgFullTotalMs;
      #endif
      case 117: return (double)sgAllocationVolume;
      #ifdef HXCPP_GC_CONCURRENT
      case 118: return (double)(sgAllocationVolume - sgNurseryVolumeStart);
      case 119: return (double)sgNurseryCapacity;
      #endif
      case 120: return (double)sgLastFullLiveBytes;
      #ifdef HXCPP_GC_CONCURRENT
      case 121: return (double)sgHeapGoal;
      case 122: return (double)sgHeapLimitWaits;
      case 123: return (double)sgHeapReleasedBytes;
      #endif
      case MEM_INFO_USAGE:
         return (double)sGlobalAlloc->MemUsage();
      case MEM_INFO_RESERVED:
         return (double)sGlobalAlloc->MemReserved();
      case MEM_INFO_CURRENT:
         return (double)sGlobalAlloc->MemCurrent();
      case MEM_INFO_LARGE:
         return (double)sGlobalAlloc->MemLarge();
   }
   return 0;
}

int   __hxcpp_gc_used_bytes()
{
   return sGlobalAlloc->MemUsage();
}

void  __hxcpp_gc_do_not_kill(Dynamic inObj)
{
   hx::GCDoNotKill(inObj.GetPtr());
}

hx::Object *__hxcpp_get_next_zombie()
{
   return hx::GCGetNextZombie();
}


void _hx_set_finalizer(Dynamic inObj, void (*inFunc)(Dynamic) )
{
   GCSetHaxeFinalizer( inObj.mPtr, inFunc );
}

void __hxcpp_set_finalizer(Dynamic inObj, void *inFunc)
{
   GCSetHaxeFinalizer( inObj.mPtr, (hx::HaxeFinalizer) inFunc );
}

void __hxcpp_add_member_finalizer(hx::Object *inObject, _hx_member_finalizer f, bool inPin)
{
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   hx::sFinalizableList.push( hx::Finalizable(inObject, f, inPin) );
}

void __hxcpp_add_alloc_finalizer(void *inAlloc, _hx_alloc_finalizer f, bool inPin)
{
   std::lock_guard<std::mutex> lock(*gSpecialObjectLock);
   hx::sFinalizableList.push( hx::Finalizable(inAlloc, f, inPin) );
}



extern "C"
{
void hxcpp_set_top_of_stack()
{
   int i = 0;
   hx::SetTopOfStack(&i,false);
}
}

void __hxcpp_enter_gc_free_zone()
{
   hx::EnterGCFreeZone();
}


bool __hxcpp_try_gc_free_zone()
{
   return hx::TryGCFreeZone();
}



void __hxcpp_exit_gc_free_zone()
{
   hx::ExitGCFreeZone();
}


void __hxcpp_gc_safe_point()
{
    if (hx::gPauseForCollect)
      hx::PauseForCollect();
}

//#define HXCPP_FORCE_OBJ_MAP

#if defined(HXCPP_M64) || defined(HXCPP_GC_MOVING) || defined(HXCPP_FORCE_OBJ_MAP)
#define HXCPP_USE_OBJECT_MAP
#endif

int __hxcpp_obj_id(Dynamic inObj)
{
   hx::Object *obj = inObj.mPtr;
   if (!obj) return -1;
   #ifdef HXCPP_USE_OBJECT_MAP
   return sGlobalAlloc->GetObjectID(obj);
   #else
   return (int)(obj);
   #endif
}

hx::Object *__hxcpp_id_obj(int inId)
{
   #ifdef HXCPP_USE_OBJECT_MAP
   return (hx::Object *)sGlobalAlloc->GetIDObject(inId);
   #else
   return (hx::Object *)(inId);
   #endif
}

#ifdef HXCPP_USE_OBJECT_MAP
unsigned int __hxcpp_obj_hash(Dynamic inObj)
{
   return __hxcpp_obj_id(inObj);
}
#else
unsigned int __hxcpp_obj_hash(Dynamic inObj)
{
   if (!inObj.mPtr) return 0;
   hx::Object *obj = inObj.mPtr;
   #if defined(HXCPP_M64)
   size_t h64 = (size_t)obj;
   return (unsigned int)(h64>>2) ^ (unsigned int)(h64>>32);
   #else
   return ((unsigned int)inObj.mPtr) >> 4;
   #endif
}
#endif




void DummyFunction(void *inPtr) { }

