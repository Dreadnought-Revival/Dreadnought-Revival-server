// dn_host_loadout.cpp -- the host-side loadout fix, and nothing else.
//
// WHY THIS EXISTS
//
// UYLoadoutManagerComponent is populated by exactly one path:
// InitializeFromPlayerData, which reads the YMmogbrain module at +0x3898, which
// requires a login the battle server never performs. LoadInstallingLadouts
// would install exactly the four T1 mediums the client offers, and it sits
// behind the same gate; there is no third caller. So on a host the manager is
// empty, every UYLoadoutManagerComponent::FindLoadoutByID misses, and
// AYGameMode::SpawnDefaultPawn refuses to create a pawn -- the player sits on
// the orbit camera watching the planet for the whole match.
//
// This hooks FindLoadoutByID and, ON A MISS ONLY, registers the four cooked
// precast loadout assets with the manager and re-runs the engine's own lookup.
// A lookup that already succeeded is never touched. It supplies data the engine
// was designed to have and then gets out of the way, so it stays correct if a
// real backend ever fills the manager.
//
// It is deliberately NOT a general-purpose mod. In particular it does not force
// PlayerController+0x948 (EYOrbitReadyState) -- the engine computes that value
// correctly from the fleet slot count, and writing to it would be lying to a
// gate rather than filling a hole. See battle-server-mod/README.md.
//
// VERIFIED ADDRESSES (DreadGame-Win64-Shipping.exe, the 2018 retail build)
//
// Every RVA below was confirmed against the PE exception directory (.pdata) as
// a real RUNTIME_FUNCTION entry, not a chained cold chunk and not the middle of
// an instruction:
//
//   0x340340-0x3404D3  UYLoadoutManagerComponent::FindLoadoutByID(mgr, id, warn)
//                      `id` is an FName; the loop compares the 8 bytes at
//                      loadout+0xB0.
//   0x3382F0-0x338330  AddLoadout(mgr, loadout, uint8 type) -- ADD ONLY.
//                      NOT 0x337450: that is AddAndActivateLoadout, whose tail
//                      calls 0x337050 unconditionally, so registering four
//                      loadouts in a row through it leaves the LAST one active.
//                      The array ends with Support, which is why every hull a
//                      player picked used to spawn as a Cerberus.
//                      Type 2 matters: the validity gate at 0x33C680 rejects
//                      loadouts recorded as type 4.
//   0xD78110-0xD789B6  StaticLoadObject/StaticLoadClass, 7 arguments.
//
// And two data offsets, from the generated SDK for this build:
//
//   0x3F63A70          GObjects (FUObjectArray)
//   0x3E069D0          GNames   (TStaticIndirectArrayThreadSafeRead)
//
// GNames is used for log text only. If its layout were wrong the worst outcome
// is an unnamed line in the log; no decision depends on it.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <math.h>
#pragma comment(lib, "ws2_32.lib")

#include <share.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "MinHook.h"
#include "precast_paths.h"

// ---------------------------------------------------------------------------
// Logging
//
// S14.4 asked for lines that are distinguishable from engine output on both the
// install and the fire. Everything here carries the [dn-host-loadout] tag and
// goes to stdout (which dn-dedicated captures) as well as a file beside the
// executable, so a host log tells you whether the hook was even present.
// ---------------------------------------------------------------------------

static FILE *g_logFile = nullptr;

static void LogOpen() {
  char path[MAX_PATH];
  if (!GetModuleFileNameA(NULL, path, MAX_PATH))
    return;
  char *slash = strrchr(path, '\\');
  if (!slash)
    return;
  strcpy_s(slash + 1, sizeof(path) - (slash + 1 - path), "dn_host_loadout.log");
  // _fsopen with _SH_DENYWR, not fopen: the CRT's fopen takes an exclusive lock
  // on Windows, so the file cannot even be COPIED while the host is running.
  // The whole point of this log is that an operator can read it during a match.
  g_logFile = _fsopen(path, "a", _SH_DENYWR);
}

// Wall-clock stamp on every line. C29 cost us a day: the log recorded the four
// precast resolutions with no times, so an 88-second hole sat in the middle of
// it unnoticed and we published a wrong cause built on top of it. A line that
// cannot be placed in time cannot be used as evidence.
static void LogStamp(char *out, size_t n) {
  SYSTEMTIME st;
  GetLocalTime(&st);
  _snprintf_s(out, n, _TRUNCATE, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute,
              st.wSecond, st.wMilliseconds);
}

static void Logf(const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
  va_end(ap);

  char ts[32];
  LogStamp(ts, sizeof(ts));

  printf("[dn-host-loadout] %s %s\n", ts, buf);
  fflush(stdout);
  if (g_logFile) {
    fprintf(g_logFile, "[dn-host-loadout] %s %s\n", ts, buf);
    fflush(g_logFile);
  }
}

// Milliseconds, for attributing cost to a phase rather than guessing at it.
static double NowMs() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// ---------------------------------------------------------------------------
// Memory safety
//
// This runs inside a live game process with no symbols. Every pointer that came
// from the game is checked before it is followed.
// ---------------------------------------------------------------------------

static bool IsReadable(const void *p, size_t n) {
  if (!p)
    return false;
  MEMORY_BASIC_INFORMATION mbi;
  if (!VirtualQuery(p, &mbi, sizeof(mbi)))
    return false;
  if (mbi.State != MEM_COMMIT)
    return false;
  const DWORD bad = PAGE_NOACCESS | PAGE_GUARD;
  if (mbi.Protect & bad)
    return false;
  const uintptr_t regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
  return (uintptr_t)p + n <= regionEnd;
}

// ---------------------------------------------------------------------------
// Just enough UE4 to find four objects
// ---------------------------------------------------------------------------

static uintptr_t g_base = 0;

#define RVA_FIND_LOADOUT_BY_ID 0x340340
#define RVA_ADD_LOADOUT 0x3382F0
#define RVA_STATIC_LOAD_CLASS 0xD78110

// CORRECTED 2026-09-24: the second argument is the PAWN, not the PlayerState
// (the null branch logs "Trying to teleport into level a null YPawn!", and the
// caller passes an IsA-checked element of an array of pawns). This function is
// no longer hooked; see HookGetNetMode (the fleet-tier write this fed was
// removed 2026-11-01). The original analysis follows, kept as a record.
//
// AYOrbitTransitionManager::TeleportPlayerIntoLevel(this, AYPlayerReplicationInfo*)
//
// The function that reads the fleet-tier gate. Verified 2026-08-15 by
// disassembly rather than inference:
//
//   0x1403d92b6  test rdx, rdx
//   0x1403d92b9  jne  0x1403d9303          ; null PRI -> a different message
//   0x1403d9303  cmp  byte ptr [rdx+0x948], 0
//   0x1403d930a  jne  0x1403d9393          ; -> teleport proceeds
//                ; fallthrough logs, at 0x1403d9360:
//                ; "Trying to teleport into level player %s that is not in orbit!"
//
// The format string has TWO identical .rdata copies (0x142edaf90 and
// 0x142edb0a0) and exactly ONE xref, to the SECOND -- the wrong-copy trap in
// CONTRIBUTING.md. Scanning .text for RIP-relative LEAs found it.
//
// rdx is AYPlayerReplicationInfo: +0x948 is m_highestFleetUnlocked in
// dread-sdk's DreadGame_Classes.h:1920, and nothing else in the SDK dump puts
// an EYFleetType there. Only rcx/rdx are read, so the two-argument passthrough
// below is complete -- [rsp+0xC0] at 0x1403d9393 is a STORE into the caller's
// home space, not a stack argument.
// UNetDriver::GetNetMode -- 0x1A5CF60-0x1A5CF8D (.pdata entry, 45 bytes):
//   if (this->IsServer())  return 1 + (GIsClient != 0);   // 1 Dedicated, 2 Listen
//   else                   return 3;                       // Client
// AActor::GetNetMode (0x1726F50) tail-jumps here with the actor's net driver.
// See HookGetNetMode.
#define RVA_NETDRIVER_GET_NET_MODE 0x1A5CF60
#define NM_DEDICATED_SERVER 1
#define NM_LISTEN_SERVER 2

// AYGameMode_Multiplayer's once-a-second timer, 0x36A080-0x36A539 (.pdata
// entry; vtable slot 0x8E0 of every multiplayer mode). Reads only rcx, so the
// one-argument passthrough is complete. See HookGameModeTimer.
#define RVA_GAMEMODE_MP_TIMER 0x36A080
#define OFF_GM_GAMESTATE 0x458        // AGameModeBase -> AGameState*
#define OFF_GM_ENABLE_SPAWN_AI 0x961  // AYGameMode_Multiplayer::m_enableSpawnAI
#define OFF_GS_GAME_MODE_TYPE 0x500   // AYGameState::m_gameModeType
#define YGMT_BOOTCAMP 18              // EYGameModeType -- the proving ground
// Team Elimination. Observed on live hosts (2026-09-29): a ?game=TE host logs
// "type 5", a TDM host "type 3". TE starts with m_enableSpawnAI 0; forcing it
// on for the whole match refilled both teams every time a bot died, so TE
// "just played like a deathmatch" (operator). TE's ROUND flow is not in this
// exe at all -- ClientPreRoundStart / ClientNewRoundStarts / ClientPostRoundEnd
// / ClientRespawnTeamElimination have FName globals (0x3E10260, 0x3E10218,
// 0x3E10268, 0x3E10298) referenced ONLY by their initializers, like
// ClientSetTopPlayerMatchStats: the server build ran rounds. What the mod does
// for TE (operator's call: "bots can be enabled but they should not respawn"):
// spawner ON until both teams are filled, then OFF, so a destroyed bot stays
// destroyed. See the timer below.
#define YGMT_TEAM_ELIMINATION 5
#ifndef OFF_GM_AI_TARGET_T1
#define OFF_GM_AI_TARGET_T1 0x980
#endif

// UYVehicleMovementComp: 0x5C4EB0-0x5C511E (.pdata entry), one argument (this).
// The only writer of +0x489. See HookVehicleViewCull.
#define RVA_VEHICLE_VIEW_CULL_SETUP 0x5C4EB0

// AYPlayerController::ClientSetPlayerRestrictions_Implementation,
// 0x5743B0-0x5744A0 (.pdata entry; referenced from 4 controller vtables, run by
// the exec thunk 0x746B40). 18 arguments: this, 16 bytes, 1 pointer (read at
// 0x5743BA-0x5744A0). See HookClientSetPlayerRestrictions.
#define RVA_CLIENT_SET_PLAYER_RESTRICTIONS_IMPL 0x5743B0
#define OFF_VMC_LOCALLY_CONTROLLED 0x488  // = owner->IsLocallyControlled()
#define OFF_VMC_VIEW_CULLED 0x489         // "cull my physics by the local camera"
#define OFF_GOBJECTS 0x3F63A70
#define OFF_GNAMES 0x3E069D0

struct FNameMin {
  int32_t ComparisonIndex;
  int32_t Number;
};

struct UObjectMin {
  void *VfTable;        // 0x00
  int32_t Flags;        // 0x08
  int32_t InternalIndex;// 0x0C
  UObjectMin *Class;    // 0x10
  FNameMin Name;        // 0x18
  UObjectMin *Outer;    // 0x20
};

struct FUObjectItemMin {
  UObjectMin *Object;
  int32_t Flags;
  int32_t ClusterIndex;
  int32_t SerialNumber;
  int32_t Pad;
};

struct FUObjectArrayMin {
  FUObjectItemMin *Objects;
  int32_t MaxElements;
  int32_t NumElements;
};

static FUObjectArrayMin *GObjects() {
  return (FUObjectArrayMin *)(g_base + OFF_GOBJECTS);
}

// Name text, for the log only. Mirrors the layout the generated SDK uses for
// this build: a pointer to a chunk table, chunks of 16384 FNameEntry pointers,
// and an FNameEntry whose ANSI text starts at +0x10 (int32 Index, 4 bytes of
// padding, FNameEntry* HashNext). Bit 0 of Index means the entry is wide.
static const char *NameText(const FNameMin &name) {
  const int32_t kElementsPerChunk = 16384;
  int32_t idx = name.ComparisonIndex;
  if (idx < 0)
    return nullptr;

  void ***chunkTablePtr = (void ***)(g_base + OFF_GNAMES);
  if (!IsReadable(chunkTablePtr, sizeof(void *)))
    return nullptr;
  void **chunkTable = (void **)*chunkTablePtr;
  if (!IsReadable(chunkTable + (idx / kElementsPerChunk), sizeof(void *)))
    return nullptr;
  void **chunk = (void **)chunkTable[idx / kElementsPerChunk];
  if (!IsReadable(chunk + (idx % kElementsPerChunk), sizeof(void *)))
    return nullptr;
  uint8_t *entry = (uint8_t *)chunk[idx % kElementsPerChunk];
  if (!IsReadable(entry, 0x20))
    return nullptr;
  if (*(int32_t *)entry & 0x1) // wide -- we only ever compare ASCII asset names
    return nullptr;
  return (const char *)(entry + 0x10);
}

// The class of a UClass is UClass, and the UClass class object is its own
// Class. That fixed point identifies it without needing GNames to be right,
// which is why it is used instead of a name lookup: StaticLoadClass takes this
// pointer, so a wrong answer here would be a wrong call rather than a wrong log
// line.
static UObjectMin *g_uclassClass = nullptr;

static UObjectMin *ResolveUClassClass() {
  if (g_uclassClass)
    return g_uclassClass;

  FUObjectArrayMin *arr = GObjects();
  if (!IsReadable(arr, sizeof(*arr)))
    return nullptr;
  int32_t count = arr->NumElements;
  if (count <= 0 || !IsReadable(arr->Objects, sizeof(FUObjectItemMin)))
    return nullptr;

  for (int32_t i = 0; i < count && i < 4096; ++i) {
    FUObjectItemMin *item = &arr->Objects[i];
    if (!IsReadable(item, sizeof(*item)))
      continue;
    UObjectMin *o = item->Object;
    if (!IsReadable(o, sizeof(*o)))
      continue;
    UObjectMin *c = o->Class;
    if (!IsReadable(c, sizeof(*c)))
      continue;
    UObjectMin *cc = c->Class;
    if (!IsReadable(cc, sizeof(*cc)))
      continue;
    if (cc->Class == cc) { // fixed point: this is UClass
      g_uclassClass = cc;
      const char *n = NameText(cc->Name);
      Logf("resolved UClass class object at %p (%s)", cc, n ? n : "<unnamed>");
      return g_uclassClass;
    }
  }
  Logf("could not resolve the UClass class object; giving up on this pass");
  return nullptr;
}

// Pin an object and its Outer chain into the GC root set, so an asset we loaded
// outside the engine's own reference graph is not collected between the load
// and the spawn. RootSet is bit 30; PendingKill (29) and Unreachable (28) are
// cleared.
static void PinToRootSet(UObjectMin *obj) {
  FUObjectArrayMin *arr = GObjects();
  if (!IsReadable(arr, sizeof(*arr)))
    return;
  for (UObjectMin *cur = obj; cur && IsReadable(cur, sizeof(*cur));
       cur = cur->Outer) {
    int32_t idx = cur->InternalIndex;
    if (idx < 0 || idx >= arr->NumElements)
      break;
    FUObjectItemMin *item = &arr->Objects[idx];
    if (!IsReadable(item, sizeof(*item)) || item->Object != cur)
      break;
    InterlockedOr((volatile LONG *)&item->Flags, (LONG)(1 << 30));
    InterlockedAnd((volatile LONG *)&item->Flags,
                   (LONG)~((1 << 28) | (1 << 29)));
  }
}

typedef void *(*tStaticLoadClass)(void *ObjectClass, void *InOuter,
                                  const wchar_t *InName,
                                  const wchar_t *Filename, int LoadFlags,
                                  void *Sandbox, bool bDoNotReconcile);

// ---------------------------------------------------------------------------
// The four precast loadouts
//
// These are the same four T1 mediums LoadInstallingLadouts would have installed,
// which is the set the client's ship-select screen offers. All four are
// registered, not just the first: an earlier version stopped at the first
// success and every player got the Assault Medium whatever they picked, because
// the other three ids kept missing.
// ---------------------------------------------------------------------------

static const wchar_t *kPrecastPaths[] = {
    L"/Game/Generic/Loadouts/Precast/T1/VH_AssaultMedium_T1_PrecastLoadout_BP."
    L"VH_AssaultMedium_T1_PrecastLoadout_BP_C",
    L"/Game/Generic/Loadouts/Precast/T1/"
    L"VH_DreadnoughtMedium_T1_PrecastLoadout_BP."
    L"VH_DreadnoughtMedium_T1_PrecastLoadout_BP_C",
    L"/Game/Generic/Loadouts/Precast/T1/VH_SniperMedium_T1_PrecastLoadout_BP."
    L"VH_SniperMedium_T1_PrecastLoadout_BP_C",
    L"/Game/Generic/Loadouts/Precast/T1/VH_SupportMedium_T1_PrecastLoadout_BP."
    L"VH_SupportMedium_T1_PrecastLoadout_BP_C",
};

static const char *kPrecastLabels[] = {
    "VH_AssaultMedium_T1",
    "VH_DreadnoughtMedium_T1",
    "VH_SniperMedium_T1",
    "VH_SupportMedium_T1",
};

static const int kPrecastCount =
    (int)(sizeof(kPrecastPaths) / sizeof(kPrecastPaths[0]));

static UObjectMin *g_precastCDO[4] = {};
static int g_precastResolved = 0;
static bool g_precastAttempted = false;

// StaticLoadClass returns the loaded UClass. Its class default object is the
// object whose Class is that UClass and which is not the UClass itself -- at
// resolve time, before any pawn spawns, the CDO is the only such object.
//
// Matching on the pointer rather than on the CDO's name is deliberate: the
// short name "Default__..._C" cannot be matched against UObject::GetFullName,
// which is what an earlier version tried, and it made all four report "could not
// resolve" before we knew whether the load itself had worked.
// ONE pass over GObjects for all four classes, and no VirtualQuery inside it.
//
// This function used to be called once per precast and used IsReadable -- i.e. a
// VirtualQuery syscall -- twice per object, over an array that holds millions of
// entries once a map is loaded. Four scans x ~2M objects x 2 syscalls is roughly
// 8 million syscalls, and it measured ~21.6 seconds per precast: the whole of
// C29's 90-second game-thread stall, misattributed at the time to
// StaticLoadClass, which the log could not distinguish because it had no
// timestamps.
//
// Per-object SEH replaces the per-object syscall. On x64 __try is table-driven
// and costs nothing when nothing faults, so a bad pointer still cannot take the
// host down -- it just skips that entry instead of aborting the scan.
static int FindCDOsForClasses(UObjectMin **classes, UObjectMin **cdosOut,
                              int count) {
  for (int i = 0; i < count; ++i)
    cdosOut[i] = nullptr;

  FUObjectArrayMin *arr = GObjects();
  if (!IsReadable(arr, sizeof(*arr)))
    return 0;

  int32_t num = arr->NumElements;
  FUObjectItemMin *items = arr->Objects;
  if (num <= 0 || !IsReadable(items, sizeof(FUObjectItemMin)))
    return 0;

  int found = 0;
  for (int32_t i = 0; i < num && found < count; ++i) {
    UObjectMin *o = nullptr;
    UObjectMin *ocls = nullptr;
    __try {
      o = items[i].Object;
      if (o)
        ocls = o->Class;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      continue;
    }
    if (!o || !ocls)
      continue;

    for (int c = 0; c < count; ++c) {
      if (cdosOut[c] || !classes[c] || o == classes[c] || ocls != classes[c])
        continue;
      // Prefer the class default object explicitly rather than relying on it
      // being the only instance. That held while this ran before any pawn
      // spawned; it stops holding the moment resolution moves earlier or later,
      // and a live instance would be silently registered in its place.
      const char *n = nullptr;
      __try {
        n = NameText(o->Name);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        n = nullptr;
      }
      if (n && strncmp(n, "Default__", 9) != 0)
        continue;
      cdosOut[c] = o;
      ++found;
      break;
    }
  }
  return found;
}

static void ResolvePrecastLoadouts() {
  if (g_precastAttempted)
    return;
  g_precastAttempted = true;

  UObjectMin *uclassClass = ResolveUClassClass();
  if (!uclassClass) {
    g_precastAttempted = false; // try again on the next miss
    return;
  }

  tStaticLoadClass StaticLoadClass =
      (tStaticLoadClass)(g_base + RVA_STATIC_LOAD_CLASS);

  // Phase 1: load the four classes. Timed individually, because C29 blamed this
  // call for the whole stall without ever measuring it.
  UObjectMin *classes[4] = {};
  double loadTotal = 0.0;
  for (int i = 0; i < kPrecastCount; ++i) {
    double t0 = NowMs();
    UObjectMin *cls = nullptr;
    __try {
      cls = (UObjectMin *)StaticLoadClass(uclassClass, nullptr,
                                          kPrecastPaths[i], nullptr, 0, nullptr,
                                          false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      cls = nullptr;
    }
    double dt = NowMs() - t0;
    loadTotal += dt;

    if (!IsReadable(cls, sizeof(UObjectMin))) {
      Logf("precast %s: StaticLoadClass returned nothing (%.0f ms)",
           kPrecastLabels[i], dt);
      continue;
    }
    PinToRootSet(cls);
    classes[i] = cls;
    Logf("precast %s: class=%p (StaticLoadClass %.0f ms)", kPrecastLabels[i],
         cls, dt);
  }

  // Phase 2: one scan of GObjects for all four default objects.
  UObjectMin *cdos[4] = {};
  double t0 = NowMs();
  int found = FindCDOsForClasses(classes, cdos, kPrecastCount);
  double scanMs = NowMs() - t0;

  for (int i = 0; i < kPrecastCount; ++i) {
    if (!classes[i])
      continue;
    if (!cdos[i]) {
      Logf("precast %s: class loaded at %p but no default object found",
           kPrecastLabels[i], classes[i]);
      continue;
    }
    PinToRootSet(cdos[i]);
    g_precastCDO[g_precastResolved++] = cdos[i];
    const char *n = NameText(cdos[i]->Name);
    Logf("precast %s: cdo=%p (%s)", kPrecastLabels[i], cdos[i],
         n ? n : "<unnamed>");
  }

  Logf("%d/%d precast loadouts resolved "
       "(StaticLoadClass %.0f ms total, one CDO scan %.0f ms, %d/%d matched)",
       g_precastResolved, kPrecastCount, loadTotal, scanMs, found,
       kPrecastCount);
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

typedef void(__fastcall *tAddLoadout)(void *mgr, void *loadout, uint8_t type);

static bool AddLoadoutGuarded(void *mgr, void *loadout) {
  __try {
    ((tAddLoadout)(g_base + RVA_ADD_LOADOUT))(mgr, loadout, 2);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// S15.1: this guard was a single pointer, so a listen server -- which has two
// player controllers, the human and the local player 256 -- could alternate
// between two managers and re-register on every alternation. A small set holds
// all of them.
static void *g_registeredFor[8] = {};
static int g_registeredCount = 0;

static bool AlreadyRegistered(void *mgr) {
  for (int i = 0; i < g_registeredCount; ++i)
    if (g_registeredFor[i] == mgr)
      return true;
  return false;
}

static void RegisterPrecastLoadouts(void *mgr) {
  if (!mgr || AlreadyRegistered(mgr))
    return;
  ResolvePrecastLoadouts();
  if (g_precastResolved == 0)
    return;
  if (g_registeredCount < (int)(sizeof(g_registeredFor) / sizeof(void *)))
    g_registeredFor[g_registeredCount++] = mgr;
  for (int i = 0; i < g_precastResolved; ++i) {
    bool ok = AddLoadoutGuarded(mgr, g_precastCDO[i]);
    Logf("register %s with manager %p -> %s", kPrecastLabels[i], mgr,
         ok ? "ok" : "EXCEPTION");
  }
}

// ---------------------------------------------------------------------------
// Any precast, on demand
//
// The four T1 mediums above are only the starter fleet. A player who fields a
// researched ship makes the host look up that ship's precast -- verified live
// 2026-09-24: "FindLoadoutByID miss for ... (Default__VH_SniperLight_T2_
// PrecastLoadout_BP_C) -> after registering: STILL MISSING", then "Active
// Loadout not found. Can't spawn" and no pawn. So a miss that the T1 set does not
// answer is resolved by NAME: "Default__<X>_C" -> <X> -> its class path from
// precast_paths.h (generated from the cooked asset list; the path cannot be
// derived, 48 of 102 precasts are outside a Precast/T<n>/ folder) ->
// StaticLoadClass -> its default object -> AddLoadout on the asking manager.
// Same mechanism as the T1 set, one class at a time, cached.
// ---------------------------------------------------------------------------

struct DynPrecast {
  const char *name; // key into kAllPrecastPaths (static storage)
  UObjectMin *cdo;  // nullptr if resolution failed (not retried)
};
static DynPrecast g_dynPrecast[128] = {};
static int g_dynPrecastCount = 0;

struct DynRegistration {
  void *mgr;
  UObjectMin *cdo;
};
static DynRegistration g_dynRegistered[256] = {};
static int g_dynRegisteredCount = 0;

static const PrecastPath *FindPrecastPath(const char *assetName) {
  for (int i = 0; i < kAllPrecastCount; ++i)
    if (strcmp(kAllPrecastPaths[i].name, assetName) == 0)
      return &kAllPrecastPaths[i];
  return nullptr;
}

// "Default__VH_SniperLight_T2_PrecastLoadout_BP_C" -> table entry, or nullptr.
static const PrecastPath *PrecastForLoadoutId(const char *idText) {
  if (!idText || strncmp(idText, "Default__", 9) != 0)
    return nullptr;
  char asset[160];
  size_t n = strlen(idText + 9);
  if (n < 3 || n >= sizeof(asset) || strcmp(idText + 9 + n - 2, "_C") != 0)
    return nullptr;
  memcpy(asset, idText + 9, n - 2);
  asset[n - 2] = 0;
  return FindPrecastPath(asset);
}

static UObjectMin *ResolvePrecastByName(const PrecastPath *pp) {
  for (int i = 0; i < g_dynPrecastCount; ++i)
    if (g_dynPrecast[i].name == pp->name)
      return g_dynPrecast[i].cdo;

  UObjectMin *cdo = nullptr;
  UObjectMin *uclassClass = ResolveUClassClass();
  if (uclassClass) {
    tStaticLoadClass StaticLoadClass =
        (tStaticLoadClass)(g_base + RVA_STATIC_LOAD_CLASS);
    double t0 = NowMs();
    UObjectMin *cls = nullptr;
    __try {
      cls = (UObjectMin *)StaticLoadClass(uclassClass, nullptr, pp->path,
                                          nullptr, 0, nullptr, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      cls = nullptr;
    }
    if (IsReadable(cls, sizeof(UObjectMin))) {
      PinToRootSet(cls);
      UObjectMin *classes[1] = {cls};
      UObjectMin *cdos[1] = {};
      FindCDOsForClasses(classes, cdos, 1);
      cdo = cdos[0];
      if (cdo)
        PinToRootSet(cdo);
    }
    Logf("precast %s (on demand): class=%p cdo=%p (%.0f ms)", pp->name, cls,
         cdo, NowMs() - t0);
  }
  if (g_dynPrecastCount < (int)(sizeof(g_dynPrecast) / sizeof(g_dynPrecast[0])))
    g_dynPrecast[g_dynPrecastCount++] = {pp->name, cdo};
  return cdo;
}

// Registers the named precast with this manager if the name is a known precast.
// Returns true if something new was registered.
static bool RegisterPrecastOnDemand(void *mgr, const char *idText) {
  const PrecastPath *pp = PrecastForLoadoutId(idText);
  if (!pp)
    return false;
  UObjectMin *cdo = ResolvePrecastByName(pp);
  if (!cdo)
    return false;
  for (int i = 0; i < g_dynRegisteredCount; ++i)
    if (g_dynRegistered[i].mgr == mgr && g_dynRegistered[i].cdo == cdo)
      return false;
  if (g_dynRegisteredCount <
      (int)(sizeof(g_dynRegistered) / sizeof(g_dynRegistered[0])))
    g_dynRegistered[g_dynRegisteredCount++] = {mgr, cdo};
  bool ok = AddLoadoutGuarded(mgr, cdo);
  Logf("register %s with manager %p -> %s", pp->name, mgr,
       ok ? "ok" : "EXCEPTION");
  return ok;
}

// ---------------------------------------------------------------------------
// The hook
// ---------------------------------------------------------------------------

typedef void *(__fastcall *tFindLoadoutByID)(void *mgr, void **id, uint8_t warn);
static tFindLoadoutByID g_origFindLoadoutByID = nullptr;


// ---------------------------------------------------------------------------
// The player's own fit
//
// Verified 2026-09-25 from the exe: a client tells the host only WHICH loadout
// it picked (ServerPlayerClickedShipLoadout(FName id)), and the host cannot
// look the fit up itself -- its mmog AutoLogin (0x2AABCB0) is a stub and its
// fleet manager (0x35FDF0) only reads the host's own account. The original
// servers were a separate build. So:
//
//   1. mmogbrain adds ?DNPID=<pid> to the YA_Connect travel address; the host
//      keeps the login URL at UNetConnection+0x198 (verified live), reached
//      via loadoutManager+0xA8 (owner controller) -> +0x5A8 (NetConnection).
//   2. The mod asks mmogbrain (GET /battle/loadout?pid=&id=, loopback) for the
//      record the client built its own loadout from.
//   3. It builds the loadout exactly as the client does in
//      HandleMmogbrainLoadoutAdded (0x348830, verified):
//        obj = StaticConstructObject(UYShipLoadout::StaticClass() 0x614E30,
//                                    outer = manager)             0xD759E0
//        FYShipImportLoadoutInfo from the record                  (0x34E550)
//        0x34D690(obj, *(owner+0x970), &info)
//        obj->m_cachedInitializationData (+0x38..) = info
//        obj+0x1B1 = obj+0x1B2 = 1
//        if !FindLoadoutByID(mgr, &obj->m_id) -> AddLoadout(mgr, obj, 2)
//
// The client picks by the precast's name, so registering a default precast
// first would shadow the player's fit: this runs BEFORE any precast fallback.
// ---------------------------------------------------------------------------

#define RVA_YSHIPLOADOUT_STATICCLASS 0x614E30
#define RVA_STATIC_CONSTRUCT_OBJECT 0xD759E0
#define RVA_LOADOUT_INIT_FROM_INFO 0x34D690
#define RVA_FSTRING_ASSIGN 0x21F5E0
#define RVA_TARRAY_INT_ASSIGN 0x1CF3240
// FName(const WIDECHAR*, EFindName). FIXED 2026-09-28: this was 0xC9CF20,
// which is the ANSI (char*) constructor -- the game calls 0xC9CF20 with
// "YMmogbrain" and 0xC9CFA0 with L"m_team". Given a wide string, 0xC9CF20
// built a garbage name: team sync logged "SetTeam not found", and the
// loadout's pid FName was garbage too (nothing read it).
#define RVA_FNAME_CTOR_WIDE 0xC9CFA0
#define OFF_COMPONENT_OWNER 0xA8
#define OFF_PC_NETCONNECTION 0x5A8
#define OFF_NETCONN_REQUEST_URL 0x198
#define OFF_OWNER_INIT_ARG 0x970

struct FStringMin {
  wchar_t *data;
  int32_t num; // characters including the terminator
  int32_t max;
};
struct TArrayIntMin {
  int32_t *data;
  int32_t num;
  int32_t max;
};
// FYShipImportLoadoutInfo, 0x70 bytes (dread-sdk DreadGame_Structs.h:4634).
struct ShipImportInfoMin {
  FNameMin loadoutID;  // 0x00
  FNameMin pid;        // 0x08
  int32_t precastID;   // 0x10
  int32_t pad14;       // 0x14
  FStringMin name;     // 0x18
  int32_t shipClass;   // 0x28
  int32_t pad2c;       // 0x2C
  FStringMin display;  // 0x30
  TArrayIntMin weapons;   // 0x40
  TArrayIntMin abilities; // 0x50
  TArrayIntMin perks;     // 0x60
};
static_assert(sizeof(ShipImportInfoMin) == 0x70, "FYShipImportLoadoutInfo size");

typedef void *(__fastcall *tStaticClass)();
typedef void *(__fastcall *tStaticConstructObject)(void *cls, void *outer,
                                                   uint64_t name, uint32_t flags,
                                                   uint32_t internalFlags,
                                                   void *tmpl, bool copyTransients,
                                                   void *instanceGraph);
typedef void(__fastcall *tLoadoutInitFromInfo)(void *obj, void *ownerArg,
                                               ShipImportInfoMin *info);
typedef void(__fastcall *tAssign)(void *dst, const void *src);
typedef FNameMin *(__fastcall *tFNameCtor)(FNameMin *out, const wchar_t *text,
                                           int findType);

// One ?KEY=value option from the controller's connection login URL (e.g.
// "DNPID=", "TEAM="), or false (the host's local player 256 has no connection).
static bool UrlOptionForController(uint8_t *owner, const wchar_t *key, char *out, size_t outLen) {
  out[0] = 0;
  __try {
    if (!IsReadable(owner, OFF_PC_NETCONNECTION + 8))
      return false;
    uint8_t *conn = *(uint8_t **)(owner + OFF_PC_NETCONNECTION);
    if (!IsReadable(conn, OFF_NETCONN_REQUEST_URL + sizeof(FStringMin)))
      return false;
    FStringMin *url = (FStringMin *)(conn + OFF_NETCONN_REQUEST_URL);
    if (!url->data || url->num <= 0 || url->num > 4096 ||
        !IsReadable(url->data, (size_t)url->num * 2))
      return false;
    const wchar_t *p = wcsstr(url->data, key);
    if (!p)
      return false;
    p += wcslen(key);
    size_t n = 0;
    while (p[n] && p[n] != L'?' && p[n] != L'&' && n + 1 < outLen) {
      out[n] = (char)p[n];
      ++n;
    }
    out[n] = 0;
    return n > 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// The same, as wide text (player names are not ASCII-only).
static bool UrlOptionWideForController(uint8_t *owner, const wchar_t *key, wchar_t *out, size_t outLen) {
  out[0] = 0;
  __try {
    if (!IsReadable(owner, OFF_PC_NETCONNECTION + 8))
      return false;
    uint8_t *conn = *(uint8_t **)(owner + OFF_PC_NETCONNECTION);
    if (!IsReadable(conn, OFF_NETCONN_REQUEST_URL + sizeof(FStringMin)))
      return false;
    FStringMin *url = (FStringMin *)(conn + OFF_NETCONN_REQUEST_URL);
    if (!url->data || url->num <= 0 || url->num > 4096 ||
        !IsReadable(url->data, (size_t)url->num * 2))
      return false;
    const wchar_t *p = wcsstr(url->data, key);
    if (!p)
      return false;
    p += wcslen(key);
    size_t n = 0;
    while (p[n] && p[n] != L'?' && p[n] != L'&' && n + 1 < outLen) {
      out[n] = p[n];
      ++n;
    }
    out[n] = 0;
    return n > 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// DNPID from the controller's connection login URL.
static bool PlayerPIDForController(uint8_t *owner, char *out, size_t outLen) {
  return UrlOptionForController(owner, L"DNPID=", out, outLen);
}

static bool PlayerPIDForManager(void *mgr, char *out, size_t outLen) {
  out[0] = 0;
  __try {
    return PlayerPIDForController(*(uint8_t **)((uint8_t *)mgr + OFF_COMPONENT_OWNER),
                                  out, outLen);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// The loadouts each player picked this match, for the match result's ship XP
// (ReportMatchResult). Recorded when mmogbrain served the fit; only touched on
// the game thread (FindLoadoutByID and the end-of-match RPC both run there).
struct FlownShips {
  char pid[80];
  char ids[512]; // comma-separated loadout ids
};
static FlownShips g_flown[128];

// The pid each controller had when its loadout was served. FIXED 2026-09-27:
// the first live match (20:53 host) sent the eom stats and then reported
// nothing -- ReportMatchResult's only silent exit was reading DNPID from the
// connection URL, which had worked for the same player's loadouts minutes
// earlier. Why it failed at match end is not known; this cache is the
// fallback, and every exit now logs.
struct ControllerPID {
  void *pc;
  char pid[80];
};
static ControllerPID g_controllerPIDs[128];

static void RememberControllerPID(void *pc, const char *pid) {
  ControllerPID *slot = nullptr;
  for (auto &c : g_controllerPIDs) {
    if (c.pc == pc) { slot = &c; break; }
    if (!slot && !c.pc) slot = &c;
  }
  if (!slot)
    return;
  slot->pc = pc;
  strncpy_s(slot->pid, sizeof(slot->pid), pid, _TRUNCATE);
}

static bool RememberedControllerPID(void *pc, char *out, size_t outLen) {
  for (auto &c : g_controllerPIDs)
    if (c.pc && c.pc == pc) {
      strncpy_s(out, outLen, c.pid, _TRUNCATE);
      return out[0] != 0;
    }
  return false;
}

static void RecordFlownShip(const char *pid, const char *id) {
  FlownShips *slot = nullptr;
  for (auto &f : g_flown) {
    if (strcmp(f.pid, pid) == 0) { slot = &f; break; }
    if (!slot && !f.pid[0]) slot = &f;
  }
  if (!slot)
    return;
  if (!slot->pid[0])
    strncpy_s(slot->pid, sizeof(slot->pid), pid, _TRUNCATE);
  for (const char *p = strstr(slot->ids, id); p; p = strstr(p + 1, id)) {
    size_t n = strlen(id);
    if ((p == slot->ids || p[-1] == ',') && (p[n] == 0 || p[n] == ','))
      return; // already recorded
  }
  if (slot->ids[0])
    strncat_s(slot->ids, sizeof(slot->ids), ",", _TRUNCATE);
  strncat_s(slot->ids, sizeof(slot->ids), id, _TRUNCATE);
}

static void ClearFlownShips(const char *pid) {
  for (auto &f : g_flown)
    if (f.pid[0] && strcmp(f.pid, pid) == 0)
      f.ids[0] = 0;
}

static const char *FlownShipsFor(const char *pid) {
  for (auto &f : g_flown)
    if (f.pid[0] && strcmp(f.pid, pid) == 0)
      return f.ids;
  return "";
}

// Minimal HTTP/1.0 GET on loopback. Returns the body, or "" on any failure.
// HttpGetLoopbackRaw fetches pathAndQuery into buf and returns where the body
// starts and how long it is. Binary-safe: the body may contain NULs (the
// scoring table is a binary mmog document).
// The HTTP status of the last HttpGetLoopbackRaw answer, 0 when mmogbrain
// gave none (unreachable, timed out). Game thread only, like the buffers.
static int g_httpLastStatus = 0;

// Any thread: everything it touches is the caller's.
static bool HttpGetLoopbackEx(const char *pathAndQuery, char *buf, int bufLen,
                              const char **bodyOut, int *bodyLenOut, DWORD timeoutMs, int *statusOut) {
  *statusOut = 0;
  static bool s_wsa = false;
  if (!s_wsa) {
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0)
      return false;
    s_wsa = true;
  }
  char host[64] = "127.0.0.1";
  int port = 8083;
  char env[80];
  DWORD n = GetEnvironmentVariableA("DN_MMOG_HTTP", env, sizeof(env));
  if (n > 0 && n < sizeof(env)) { // "host:port"
    char *colon = strrchr(env, ':');
    if (colon) {
      *colon = 0;
      strncpy_s(host, sizeof(host), env, _TRUNCATE);
      port = atoi(colon + 1);
    }
  }
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET)
    return false;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeoutMs, sizeof(timeoutMs));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeoutMs, sizeof(timeoutMs));
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons((u_short)port);
  inet_pton(AF_INET, host, &a.sin_addr);
  if (connect(s, (sockaddr *)&a, sizeof(a)) != 0) {
    closesocket(s);
    return false;
  }
  char req[4096];
  int rl = _snprintf_s(req, sizeof(req), _TRUNCATE,
                       "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                       pathAndQuery, host);
  if (rl <= 0 || send(s, req, rl, 0) != rl) {
    closesocket(s);
    return false;
  }
  int total = 0, got;
  while (total < bufLen - 1 && (got = recv(s, buf + total, bufLen - 1 - total, 0)) > 0)
    total += got;
  closesocket(s);
  buf[total] = 0;
  if (total < 12 || strncmp(buf, "HTTP/1.", 7) != 0)
    return false;
  *statusOut = atoi(buf + 9);
  if (*statusOut != 200)
    return false;
  const char *b = strstr(buf, "\r\n\r\n");
  if (!b)
    return false;
  *bodyOut = b + 4;
  *bodyLenOut = total - (int)(b + 4 - buf);
  return true;
}

// Game thread: waits up to 2 s, and the whole match waits with it.
static bool HttpGetLoopbackRaw(const char *pathAndQuery, char *buf, int bufLen,
                               const char **bodyOut, int *bodyLenOut) {
  return HttpGetLoopbackEx(pathAndQuery, buf, bufLen, bodyOut, bodyLenOut, 2000, &g_httpLastStatus);
}

static bool HttpGetLoopback(const char *pathAndQuery, char *body, size_t bodyLen) {
  body[0] = 0;
  static char buf[8192];
  const char *b;
  int n;
  if (!HttpGetLoopbackRaw(pathAndQuery, buf, (int)sizeof(buf), &b, &n))
    return false;
  strncpy_s(body, bodyLen, b, _TRUNCATE);
  return true;
}

static const char *FieldValue(const char *body, const char *key, char *out, size_t outLen) {
  size_t kl = strlen(key);
  for (const char *line = body; line && *line;) {
    const char *end = strchr(line, '\n');
    size_t len = end ? (size_t)(end - line) : strlen(line);
    if (len > kl && strncmp(line, key, kl) == 0 && line[kl] == '=') {
      size_t vl = len - kl - 1;
      if (vl >= outLen)
        vl = outLen - 1;
      memcpy(out, line + kl + 1, vl);
      out[vl] = 0;
      return out;
    }
    line = end ? end + 1 : nullptr;
  }
  out[0] = 0;
  return nullptr;
}

static int ParseInts(const char *csv, int32_t *out, int maxN) {
  int n = 0;
  while (csv && *csv && n < maxN) {
    out[n++] = (int32_t)strtol(csv, nullptr, 10);
    const char *c = strchr(csv, ',');
    csv = c ? c + 1 : nullptr;
  }
  return n;
}

static bool MatchIDFromCommandLine(char *out, size_t outLen);

// refused (optional): set when mmogbrain answered 403 -- the ship is the
// player's but of a tier this match's fleet does not hold (a Recruit match
// is tiers I-II; the stock client offers only the match fleet's ships, so
// only a changed client asks). The caller then registers NO precast either:
// the default precast of that same ship is what the fallback would spawn.
// A 404 or no answer keeps the fallback, as before.
static bool RegisterPlayerLoadout(void *mgr, void **id, const char *idText, bool *refused = nullptr) {
  if (refused)
    *refused = false;
  if (!idText)
    return false;
  char pid[80];
  if (!PlayerPIDForManager(mgr, pid, sizeof(pid)))
    return false; // not a connected player (e.g. the host's local player)

  char path[512], body[4096], match[96];
  if (MatchIDFromCommandLine(match, sizeof(match)))
    _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/loadout?pid=%s&id=%s&match=%s", pid, idText, match);
  else
    _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/loadout?pid=%s&id=%s", pid, idText);
  if (!HttpGetLoopback(path, body, sizeof(body))) {
    if (g_httpLastStatus == 403) {
      Logf("player loadout: %s for %s -- REFUSED by mmogbrain (tier not allowed in this match's fleet); no ship registered",
           idText, pid);
      if (refused)
        *refused = true;
      return false;
    }
    Logf("player loadout: %s for %s -- mmogbrain has no record (or unreachable); falling back to the default precast",
         idText, pid);
    return false;
  }
  RecordFlownShip(pid, idText);
  __try {
    RememberControllerPID(*(void **)((uint8_t *)mgr + OFF_COMPONENT_OWNER), pid);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }

  char v[512];
  static wchar_t nameW[128], displayW[512];
  ShipImportInfoMin info = {};
  info.loadoutID = *(FNameMin *)id;
  static wchar_t pidW[80];
  MultiByteToWideChar(CP_UTF8, 0, pid, -1, pidW, 80);
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&info.pid, pidW, 1 /* FNAME_Add */);
  info.precastID = (int32_t)strtol(FieldValue(body, "precast", v, sizeof(v)) ? v : "0", nullptr, 10);
  info.shipClass = (int32_t)strtol(FieldValue(body, "class", v, sizeof(v)) ? v : "0", nullptr, 10);
  FieldValue(body, "name", v, sizeof(v));
  int nl = MultiByteToWideChar(CP_UTF8, 0, v, -1, nameW, 128);
  info.name = {nameW, nl > 0 ? nl : 1, 128};
  FieldValue(body, "display", v, sizeof(v));
  int dl = MultiByteToWideChar(CP_UTF8, 0, v, -1, displayW, 512);
  info.display = {displayW, dl > 0 ? dl : 1, 512};
  // Same shapes 0x34E550 builds: 3 weapon entries (2 slots + a trailing 0),
  // 4 abilities, 4 perks, positional.
  static int32_t weapons[3], abilities[4], perks[4];
  memset(weapons, 0, sizeof(weapons));
  memset(abilities, 0, sizeof(abilities));
  memset(perks, 0, sizeof(perks));
  ParseInts(FieldValue(body, "weapons", v, sizeof(v)), weapons, 2);
  ParseInts(FieldValue(body, "abilities", v, sizeof(v)), abilities, 4);
  ParseInts(FieldValue(body, "perks", v, sizeof(v)), perks, 4);
  info.weapons = {weapons, 3, 3};
  info.abilities = {abilities, 4, 4};
  info.perks = {perks, 4, 4};

  uint8_t *obj = nullptr;
  __try {
    void *cls = ((tStaticClass)(g_base + RVA_YSHIPLOADOUT_STATICCLASS))();
    obj = (uint8_t *)((tStaticConstructObject)(g_base + RVA_STATIC_CONSTRUCT_OBJECT))(
        cls, mgr, 0, 0, 0, nullptr, false, nullptr);
    if (!obj)
      return false;
    uint8_t *owner = *(uint8_t **)((uint8_t *)mgr + OFF_COMPONENT_OWNER);
    void *ownerArg = IsReadable(owner, OFF_OWNER_INIT_ARG + 8)
                         ? *(void **)(owner + OFF_OWNER_INIT_ARG) : nullptr;
    ((tLoadoutInitFromInfo)(g_base + RVA_LOADOUT_INIT_FROM_INFO))(obj, ownerArg, &info);
    // m_cachedInitializationData, copied field by field as the client does
    // (engine allocations for the strings and arrays; ours stay ours).
    tAssign fstr = (tAssign)(g_base + RVA_FSTRING_ASSIGN);
    tAssign tarr = (tAssign)(g_base + RVA_TARRAY_INT_ASSIGN);
    *(FNameMin *)(obj + 0x38) = info.loadoutID;
    *(FNameMin *)(obj + 0x40) = info.pid;
    *(int32_t *)(obj + 0x48) = info.precastID;
    fstr(obj + 0x50, &info.name);
    *(int32_t *)(obj + 0x60) = info.shipClass;
    fstr(obj + 0x68, &info.display);
    tarr(obj + 0x78, &info.weapons);
    tarr(obj + 0x88, &info.abilities);
    tarr(obj + 0x98, &info.perks);
    *(uint16_t *)(obj + 0x1B1) = 0x0101;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("player loadout: EXCEPTION building %s for %s", idText, pid);
    return false;
  }

  if (g_origFindLoadoutByID(mgr, (void **)(obj + 0xB0), 0))
    return true; // already there (the id matched an existing entry)
  bool ok = AddLoadoutGuarded(mgr, obj);
  Logf("player loadout: %s for %s -> precast %d, weapons %d/%d, abilities %d/%d/%d/%d -> %s",
       idText, pid, info.precastID, weapons[0], weapons[1], abilities[0],
       abilities[1], abilities[2], abilities[3], ok ? "registered" : "EXCEPTION");
  return ok;
}

static void *__fastcall HookFindLoadoutByID(void *mgr, void **id,
                                            uint8_t warn) {
  if (!g_origFindLoadoutByID)
    return nullptr;

  void *found = g_origFindLoadoutByID(mgr, id, warn);

  // The engine answered. Never second-guess it -- this is what keeps the hook
  // correct if a real backend ever populates the manager.
  if (found || !mgr || !id)
    return found;

  // Registering calls back into the manager, which re-enters this hook. The
  // per-manager guard in RegisterPrecastLoadouts already terminates that; this
  // makes the re-entrancy explicit rather than incidental.
  static thread_local bool s_inRetry = false;
  if (s_inRetry)
    return found;
  s_inRetry = true;

  static int s_logged = 0;
  bool verbose = (s_logged++ < 8);

  // Print the id as text as well as hex. The hex alone is not enough to tell a
  // successful lookup from a lookup of the wrong thing: two runs in which the
  // player picked visibly different hulls both logged 0x21F0F, and "FOUND"
  // looks identical either way. The name says which hull was actually asked
  // for, so a wrong hull shows up here rather than on the player's screen.
  uint64_t want = IsReadable(id, 8) ? *(uint64_t *)id : 0ull;
  const char *wantText = nullptr;
  if (IsReadable(id, 8))
    wantText = NameText(*(FNameMin *)id);

  // Order matters: the client picks by the precast's name, so the player's
  // own fit must be registered before any default precast could shadow it.
  void *retry = nullptr;
  bool refused = false;
  if (RegisterPlayerLoadout(mgr, id, wantText, &refused))
    retry = g_origFindLoadoutByID(mgr, id, 0);
  // Otherwise that ship's default precast, on demand...
  if (!retry && !refused && RegisterPrecastOnDemand(mgr, wantText))
    retry = g_origFindLoadoutByID(mgr, id, 0);
  // ...and the original four-T1 set as the last resort. Neither for a ship
  // mmogbrain refused: the lookup stays a miss, as for an id nobody has.
  if (!retry && !refused) {
    RegisterPrecastLoadouts(mgr);
    retry = g_origFindLoadoutByID(mgr, id, 0);
  }

  s_inRetry = false;

  if (verbose)
    Logf("FindLoadoutByID miss for FName 0x%llX (%s) -> after registering: %s",
         (unsigned long long)want, wantText ? wantText : "<unresolved>",
         retry ? "FOUND" : "STILL MISSING");

  return retry;
}

// ---------------------------------------------------------------------------
// Gating and entry point
// ---------------------------------------------------------------------------

// A battle server, not a client. game-manager's spawner is the only thing that
// passes -MatchID=, so its presence identifies a headless host. A player's
// client never has it, which is what makes it safe for this DLL to sit in a
// directory both processes load from.
static bool IsBattleServer() {
  const wchar_t *cmd = GetCommandLineW();
  if (!cmd)
    return false;
  for (const wchar_t *p = cmd; *p; ++p) {
    if ((p[0] == L'-' || p[0] == L'/') && _wcsnicmp(p + 1, L"MatchID", 7) == 0)
      return true;
  }
  return false;
}

// The PostLogin spawn bypass (dread-sdk's ServerRestartPlayer route, which
// skipped ship selection) and the fleet-tier write were removed 2026-11-01:
// both were off on every live host, and the fleet tier was DISPROVED on
// 2026-09-24 (the orbit gate reads the pawn; the real cause was the net mode,
// see HookGetNetMode). Git history keeps the code.

// ---------------------------------------------------------------------------
// Dedicated net mode: let the game's own dedicated-server path run the orbit
//
// Why players never leave orbit (verified 2026-09-24 by disassembly and the
// full battle-server log run/battle-logs/battle-20260923-204528-port7777.log):
//
//   - The teleport into the arena needs the pawn's in-orbit state, which the
//     orbit sequence sets only once the GameState readiness mask is complete
//     (AYGameState_MP+0x1D60 == 0xF, AGENT-CHAT S39).
//   - On a DEDICATED server the game completes that mask itself.
//     0x3ACA40, called from ServerReadyForJoining (0x592350) and
//     ClientLoadingCompleted (0x390970), does:
//         if Role == Authority:
//             if GetNetMode() == NM_DedicatedServer: set bits 0x1|0x2|0x4|0x8
//         set bit 0x10
//         if Role == Authority: StartOrbitTransition
//   - Our host is the shipping GAME exe, which is never dedicated: engine
//     PreInit sets GIsClient = 1 on every non-commandlet launch (0x228F71),
//     whatever the command line says -- which is why "-server" and dropping it
//     changed nothing (S43). So GetNetMode() answers 2 (listen), the mask stops
//     at 0x2 (only OrbitLevelReady), and TeleportPlayersFromOrbit logs "not in
//     orbit" for every player. The log shows ServerReadyForJoining and
//     StartOrbitTransition running, and none of the other three bits.
//
// The fix: a server net driver reports DEDICATED instead of LISTEN. Nothing is
// forced; the engine then takes the path the shipping servers took. Clients
// are untouched (their net driver is not a server, the original answers 3),
// and GIsClient itself is left alone, so client-only systems in this process
// keep the state they initialised with.
//
// Calls the original first and only changes a LISTEN answer, per the hooking
// checklist. Logs the first rewrites so the effect is visible.
typedef int(__fastcall *tGetNetMode)(void *netDriver);
static tGetNetMode g_origGetNetMode = nullptr;

static int __fastcall HookGetNetMode(void *netDriver) {
  int mode = g_origGetNetMode(netDriver);
  if (mode != NM_LISTEN_SERVER)
    return mode;
  static volatile LONG s_logged = 0;
  if (InterlockedIncrement(&s_logged) <= 3)
    Logf("net mode: net driver %p answered LISTEN (2); reporting DEDICATED (1) "
         "so the game's dedicated-server orbit path runs",
         netDriver);
  return NM_DEDICATED_SERVER;
}

// ---------------------------------------------------------------------------
// CPU: the frame limiter's busy wait, and the server's own tick rate
//
// UEngine's frame limiter (0x1CA08E0-, chunks up to 0x1CA0BF7) sleeps until
// 2 ms before the next frame is due and spends the rest -- or the whole wait
// when it is under 5 ms -- in a loop of FPlatformProcess::Sleep(0) (0xCC5C20,
// call at 0x1CA0BC3), which keeps the core busy. Hosts run at about 57 frames
// a second (measured on 12 live hosts, 2026-12-23). The mod turns only that
// call into Sleep(1); a frame can start up to a millisecond late, nothing else
// changes.
//
// The game's own config caps a server at NetServerMaxTickRate=30 (in its
// paks), but these hosts start as a listen server and got the player's limit,
// SmoothedFrameRateRange up to 60. So they are capped with the engine's own
// t.MaxFPS (setter 0x198B1B0). Measured side by side with 16 bots: 24% of a
// core at 30 instead of 47% at 60. DN_HOST_MAX_FPS=<n> sets another cap, 0 = none.
//
// 35 since 2026-12-30 (operator, players report lag); the original is 30. Live
// hosts held their 30 at 22 matches, 6.9 of 12 cores. 40 would put the automatic
// match limit (about 28 at 30) under the daily peak of 23-24 matches.
#define HOST_MAX_FPS 35.0f
#define RVA_PLATFORM_SLEEP 0xCC5C20
#define RVA_LIMITER_SPIN_RETURN 0x1CA0BC8
#define RVA_SET_MAX_FPS 0x198B1B0
typedef void(__fastcall *tPlatformSleep)(float seconds);
static tPlatformSleep g_origPlatformSleep = nullptr;

static void __fastcall HookPlatformSleep(float seconds) {
  if ((uintptr_t)__builtin_return_address(0) == g_base + RVA_LIMITER_SPIN_RETURN) {
    static bool s_first = true; // game thread only
    if (s_first) {
      s_first = false;
      char env[16];
      DWORD n = GetEnvironmentVariableA("DN_HOST_MAX_FPS", env, sizeof(env));
      float fps = n > 0 && n < sizeof(env) ? (float)atof(env) : HOST_MAX_FPS;
      if (fps < 10.0f || fps > 120.0f)
        fps = 0.0f;
      if (fps > 0.0f)
        ((void(__fastcall *)(float))(g_base + RVA_SET_MAX_FPS))(fps);
      Logf("frame limiter: sleeps instead of spinning; frame rate cap %.0f (0 = the game's own)", fps);
    }
    Sleep(1);
    return;
  }
  g_origPlatformSleep(seconds);
}

// ---------------------------------------------------------------------------
// AI in the proving ground
//
// Verified 2026-09-24 (disassembly + live memory of a BC host):
//   - Every NPC spawn path ends in game-mode virtual 0x9D0 (0x3678F0), which
//     fills the teams (0x381FA0 -> per-NPC 0x3671C0 -> StartCombat) only if
//     GameMode+0x961 m_enableSpawnAI or +0x962 is set. +0x962 is written only by
//     the cheat-manager commands SpawnAI / SpawnAITeams (0x32AC10, 0x32AD90).
//   - For the proving ground the natural caller is this timer, at 0x36A806:
//     m_enableSpawnAI && !GameState.m_isMatchStarted && m_remainingTime <= 50.
//   - Native constructors: Multiplayer 0x361DF0 writes 0x961 = 0, TrainingMatch
//     0x362840 writes 1. GameInfo_BC_BP does not override it, so on our host it
//     read 0 with 45 NPC entries loaded and nothing ever spawned.
//   - Writing the byte live (scratchpad bcpoke.py) made the game fill both teams
//     at the 50 s mark (T1 7 + the player, T2 8) and log "StartCombat - starting
//     combat"; the operator fought the bots.
//
// So this sets the designer switch the mode's own AI data is waiting for; the
// game does the rest. Limited to Bootcamp: PvP modes have no bots by design.
typedef void(__fastcall *tGameModeTimer)(void *gameMode);
static tGameModeTimer g_origGameModeTimer = nullptr;

static void PlayersTick(uint8_t *gm);
static void ClassTimeTick(uint8_t *gm);
static void SpeedCheckTick(uint8_t *gm);
static void NetStatsTick(uint8_t *gm);

// Bots in every multiplayer mode. Added 2026-09-28 at the operator's request. The spawner only fills a team from the
// mode's own bot list (gm+0x968, count gm+0x970) up to its team size
// (gm+0x97C); whether a PvP map loads such a list is NOT known yet -- the
// once-per-game-mode log line below answers it for each mode.
#define OFF_GM_NPC_COUNT 0x970
#define OFF_GM_TEAM_SIZE 0x97C
#define OFF_GM_NPC_SPAWN_DEBUG 0x98D // bool read only by GetRandSpawnForNPC's class-count log (0x371B50)
#define YGMT_TDM 3                   // EYGameModeType, host log "type 3" on Team Deathmatch
#define YGMT_TURBO_TDM 21            // host log "type 21" on Turbo TDM
#define YGMT_POD_TDM 4               // host log "type 4" on Ceres Awakens

static void FlushPendingEomStats();

static void OnslaughtCreepTick(uint8_t *gm);
static void HavocDirectorTick(uint8_t *gm);
static void ConquestTick(uint8_t *gm);
static void ReportFarAway(uint8_t *pawn, const char *what);
static void NpcAiStartTick(uint8_t *gm);
static void BotTuneTick(uint8_t *gm);
static void BotTacticsTick(uint8_t *gm);
static void PathStatsTick(uint8_t *gm);
static void StuckBotsTick(uint8_t *gm);
static void FocusFireTick(uint8_t *gm);
static void CloakDiagTick(uint8_t *gm);

static bool ClassChainContains(UObjectMin *obj, const char *needle);

// Team Elimination rounds, defined with the Havoc code (they use its helpers).
static void TeRoundsTick(uint8_t *gm);
static void TeOnShipKilled(void *gameMode, void *victimCtrl, int victimClass);
static void TeOnKill(void *gameMode, void *killer, void *victimPawn, int victimClass, int victimTeam);
static bool TeHoldBots(); // between rounds: the refilled bots wait for the round start
static void TeFixLeader(uint8_t *gm);
static void EscalationTick(uint8_t *gm);
static void EscOnShipKilled(void *victimCtrl, void *victimPawn);

static void TurboFeatsTick(); // with the Havoc boosts
static bool g_featsTurbo = false; // a Turbo TDM host
static void __fastcall HookGameModeTimer(void *gameMode) {
  uint8_t *gm = (uint8_t *)gameMode;
  if (g_featsTurbo)
    TurboFeatsTick();
  if (IsReadable(gm + OFF_GM_ENABLE_SPAWN_AI, 1) &&
      IsReadable(gm + OFF_GM_GAMESTATE, sizeof(void *))) {
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (gs && IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1)) {
      int type = gs[OFF_GS_GAME_MODE_TYPE];
      static void *s_reported = nullptr;
      if (s_reported != gameMode && IsReadable(gm + OFF_GM_TEAM_SIZE, 4)) {
        s_reported = gameMode;
        Logf("bots: game mode %p type %d: bot list %d entries, team size %d",
             gameMode, type, *(int32_t *)(gm + OFF_GM_NPC_COUNT),
             *(int32_t *)(gm + OFF_GM_TEAM_SIZE));
        // Bot team composition, measured (2026-12-14): the game's own spawn
        // debug flag. AYGameMode_Multiplayer::GetRandSpawnForNPC (0x371B50)
        // picks each bot's ship: it counts the five classes on the bot's team
        // (players and bots), keeps the classes under
        // m_maxSpawnsPerClassInATeam (gm+0x988, 2 in every mode here), narrows
        // the bot list entry's spawn IDs to those classes and the team's tier
        // -- falling back to ALL of the entry's ships when none fits -- and
        // picks one at random. With gm+0x98D set it logs, per spawn, "classes
        // count for team %d:", "possible classes after base class limit:" and
        // the candidate ships (error level, so always written). Team
        // Deathmatch and Turbo TDM only, to find how often the fallback
        // stacks one class before the composition is changed.
        if ((type == YGMT_TDM || type == YGMT_TURBO_TDM) && IsReadable(gm + OFF_GM_NPC_SPAWN_DEBUG, 1)) {
          gm[OFF_GM_NPC_SPAWN_DEBUG] = 1;
          Logf("bots: spawn debug on (type %d): the game logs each bot's class choice", type);

        }
      }
      // TE: fill once, then no respawns. The fill has happened once the AI
      // targets are set (gm+0x980/0x984, written by 0x3678F0 when the teams are
      // filled -- the same signal bot balance uses); 15 s later the spawner is
      // switched off for the rest of the match.
      static void *s_teFilled = nullptr;
      static DWORD s_teFilledAt = 0;
      static void *s_teStopped = nullptr;
      if (type == YGMT_TEAM_ELIMINATION && s_teStopped != gameMode &&
          IsReadable(gm + OFF_GM_AI_TARGET_T1, 8)) {
        bool filled = *(int32_t *)(gm + OFF_GM_AI_TARGET_T1) > 0 ||
                      *(int32_t *)(gm + OFF_GM_AI_TARGET_T1 + 4) > 0;
        if (filled && s_teFilled != gameMode) {
          s_teFilled = gameMode;
          s_teFilledAt = GetTickCount();
        }
        if (s_teFilled == gameMode && GetTickCount() - s_teFilledAt > 15000 &&
            gm[OFF_GM_ENABLE_SPAWN_AI]) {
          gm[OFF_GM_ENABLE_SPAWN_AI] = 0;
          s_teStopped = gameMode;
          Logf("bots: Team Elimination %p -- teams filled, m_enableSpawnAI 1 -> 0: "
               "destroyed bots no longer respawn", gameMode);
        }
      }
      // Not on a PvE season episode (YGameMode_PVE: Horde, Escort): its waves
      // come from the map's own PVE managers, and the multiplayer bot fill
      // has nothing to do there (2026-10-09, probe host on PVE_S1E1).
      static int s_pve = -1;
      static void *s_pveFor = nullptr;
      if (s_pveFor != gameMode) {
        s_pveFor = gameMode;
        s_pve = ClassChainContains((UObjectMin *)gameMode, "YGameMode_PVE") ? 1 : 0;
        if (s_pve)
          Logf("pve: game mode %p (type %d) is a PvE episode -- no multiplayer bot fill", gameMode, type);
      }
      if (gm[OFF_GM_ENABLE_SPAWN_AI] == 0 && s_teStopped != gameMode && !s_pve) {
        gm[OFF_GM_ENABLE_SPAWN_AI] = 1;
        Logf("bots: game mode %p (type %d) m_enableSpawnAI 0 -> 1. The game fills "
             "both teams when the pre-match countdown reaches 50 s%s.",
             gameMode, type,
             type == YGMT_TEAM_ELIMINATION ? " (Team Elimination: switched off again once filled)" : "");
      }
    }
  }
  g_origGameModeTimer(gameMode);
  OnslaughtCreepTick(gm);
  HavocDirectorTick(gm);
  TeRoundsTick(gm);
  ConquestTick(gm);
  NpcAiStartTick(gm);
  BotTuneTick(gm);
  PlayersTick(gm);
  BotTacticsTick(gm);
  PathStatsTick(gm);
  StuckBotsTick(gm);
  FocusFireTick(gm);
  CloakDiagTick(gm);
  EscalationTick(gm);
  ClassTimeTick(gm);
  SpeedCheckTick(gm);
  NetStatsTick(gm);
  FlushPendingEomStats();
}

// ---------------------------------------------------------------------------
// Onslaught match points
//
// Operator report 2026-10-07: "the game should finish if 1 of the teams reaches
// 300 points but now it finishes at around 248 points".
//
// Verified in the exe and the cooked assets (2026-10-07):
//   - Onslaught is YGameMode_Invasion / YGameState_Invasion (host mode code
//     "IVN", m_gameModeType 16). GameState_Onslaught_BP sets
//     m_matchPointsForWinning 300 (+0x1E28) and the points per kill:
//     m_playerkillPoints 7 (+0x1E2C), m_smallCreepkillPoints 1 (+0x1E30),
//     m_midCreepkillPoints 2 (+0x1E34), m_bigCreepkillPoints 30 (+0x1E38); the
//     replicated creep-kill counters sit at +0x1E3C.. (small/mid/big T1, then
//     T2). GameInfo_Onslaught_BP sets m_killsForWinning 30.
//   - NOTHING in this exe reads +0x1E28 or writes the creep counters (full
//     scan of .text for those displacements). The points rule was server-build
//     code, like Team Elimination's rounds.
//   - What does end an Onslaught match here is the deathmatch rule: the kill
//     handler 0x375F30 adds 1 to the killer's team (GameState +0x1DF0/+0x1DF4,
//     only for victims whose vtable +0x7E0 is false -- not creeps) and calls
//     vtable +0x8D0 = 0x3685C0, which ends the match when a team's kills reach
//     the game mode's m_killsForWinning (+0x9DC = 30). 30 kills x 7 points plus
//     creeps is the ~248 the operator saw.
//   - The winner is the team with more KILLS (0x384C90 writes GameState
//     +0x4E8: 1 team 1, 2 team 2, 3 draw).
//
// So for Onslaught the mod: lifts the kill limit (game mode +0x9DC only; the
// GameState's copy the clients see stays), counts creep kills into the
// GameState's own counters, ends the match through EndMatch (vtable +0x668,
// as 0x3685C0 does) when a team reaches m_matchPointsForWinning, and makes the
// winner the team with more points.
//
// Which creep is which: the AI ships are VH_ONS_AITarget{L,M,H}_Pawn_BP (H has
// _V/_L tier variants). Their scoring events name them: AITargetL "Fighter",
// AITargetM "Assault Ship", AITargetH "Command Ship" (ribbon names), and the
// datamine's NPC Onslaught weapons list the same three. GUESS: L = small,
// M = mid, H = big, which also matches the points (fighter 1, command ship 30).
#define RVA_TDM_KILLED 0x375F30          // AYGameMode_TDM::Killed (vtable)
#define RVA_TDM_DETERMINE_LEADER 0x384C90 // writes GameState +0x4E8 from kills
#define YGMT_INVASION 16
#define OFF_GM_KILLS_FOR_WINNING 0x9DC
#define OFF_GS_KILLS_T1 0x1DF0
#define OFF_GS_KILLS_T2 0x1DF4
#define OFF_GS_WINNING_TEAM 0x4E8
#define OFF_GS_ONS_POINTS_TO_WIN 0x1E28
#define OFF_GS_ONS_PLAYER_POINTS 0x1E2C   // then small, mid, big (+4 each)
#define OFF_GS_ONS_CREEP_KILLS 0x1E3C     // small, mid, big T1, then T2 (+4 each)
// m_currentSpawnCountBigCreepT1/T2, replicated with OnRep_SpawnCommandT1/T2 (names
// from the property construction 0x87F770): the client's "command ship" spawn
// notice. Nothing in the exe writes them.
#define OFF_GS_ONS_BIG_SPAWNS 0x1E54
#define OFF_CONTROLLER_PAWN 0x3C8         // as 0x375F30 reads the killer's ship
#define OFF_SHIP_TEAM 0x8C0               // 0x57C100: a ship's EYTeam
#define VT_GM_END_MATCH 0x668
#define ONS_KILL_LIMIT_OFF 1000000
#define OFF_GS_WINNING_TEAM_FINAL 0x56B // GameState final match result (0 while playing)
#define OFF_PAWN_IS_AI_TARGET 0x950 // YPawn: what vtable +0x7E0 returns
#define OFF_GS_MATCH_RUNNING 0x569 // m_isMatchStarted (same value defined again with the AI start below)
#define OFF_GS_MATCH_OVER 0x56A
#ifndef OFF_USTRUCT_SUPER
#define OFF_USTRUCT_SUPER 0x30
#endif

typedef void(__fastcall *tTdmKilled)(void *gm, void *killer, void *victimCtrl,
                                     void *victimPawn, void *damageType);
static tTdmKilled g_origTdmKilled = nullptr;
typedef void(__fastcall *tDetermineLeader)(void *gm);
static tDetermineLeader g_origDetermineLeader = nullptr;

struct OnslaughtMatch {
  void *gm;
  int creeps[2][3];    // [team-1][small, mid, big]
  bool ended;
};
static OnslaughtMatch g_ons = {};

static uint8_t *InvasionGameState(uint8_t *gm) {
  if (!gm || !IsReadable(gm + OFF_GM_GAMESTATE, sizeof(void *)))
    return nullptr;
  uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
  if (!gs || !IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) ||
      gs[OFF_GS_GAME_MODE_TYPE] != YGMT_INVASION ||
      !IsReadable(gs + OFF_GS_KILLS_T1, OFF_GS_ONS_CREEP_KILLS + 24 - OFF_GS_KILLS_T1))
    return nullptr;
  return gs;
}

// The GameState's points per kill and target, or the cooked defaults when a
// value is missing.
static void OnslaughtRules(uint8_t *gs, int *perPlayer, int perCreep[3], int *target) {
  const int def[4] = {7, 1, 2, 30};
  int32_t *v = (int32_t *)(gs + OFF_GS_ONS_PLAYER_POINTS);
  *perPlayer = v[0] > 0 ? v[0] : def[0];
  for (int i = 0; i < 3; ++i)
    perCreep[i] = v[1 + i] > 0 ? v[1 + i] : def[1 + i];
  int32_t t = *(int32_t *)(gs + OFF_GS_ONS_POINTS_TO_WIN);
  *target = t > 0 ? t : 300;
}

static int OnslaughtPoints(uint8_t *gs, int team /*1 or 2*/) {
  int perPlayer, perCreep[3], target;
  OnslaughtRules(gs, &perPlayer, perCreep, &target);
  int kills = *(int32_t *)(gs + (team == 1 ? OFF_GS_KILLS_T1 : OFF_GS_KILLS_T2));
  int pts = kills * perPlayer;
  for (int i = 0; i < 3; ++i)
    pts += g_ons.creeps[team - 1][i] * perCreep[i];
  return pts;
}

// 0 small, 1 mid, 2 big; -1 not a creep. Walks the class chain so a tier
// variant (VH_ONS_AITargetH_Pawn_V_BP) is found by its own name.
static int CreepSize(void *pawn) {
  UObjectMin *cls = IsReadable(pawn, sizeof(UObjectMin)) ? ((UObjectMin *)pawn)->Class : nullptr;
  for (int depth = 0; cls && depth < 6 && IsReadable(cls, OFF_USTRUCT_SUPER + 8); ++depth) {
    const char *n = NameText(cls->Name);
    if (n) {
      if (strstr(n, "AITargetH")) return 2;
      if (strstr(n, "AITargetM")) return 1;
      if (strstr(n, "AITargetL")) return 0;
    }
    cls = *(UObjectMin **)((uint8_t *)cls + OFF_USTRUCT_SUPER);
  }
  return -1;
}

static const char *ClassNameOf(void *obj) {
  if (!IsReadable(obj, sizeof(UObjectMin)) || !IsReadable(((UObjectMin *)obj)->Class, sizeof(UObjectMin)))
    return "?";
  const char *n = NameText(((UObjectMin *)obj)->Class->Name);
  return n ? n : "?";
}

static int ShipTeam(void *pawn) {
  if (!pawn || !IsReadable((uint8_t *)pawn + OFF_SHIP_TEAM, 1))
    return 0;
  int t = ((uint8_t *)pawn)[OFF_SHIP_TEAM];
  return (t == 1 || t == 2) ? t : 0;
}

// GameState +0x4E8 to the team with more points; false when a team has no
// players (the original's own +0x4F8/+0x4FC branches decide those).
static bool SetLeaderByPoints(uint8_t *gs, int p1, int p2) {
  if (!IsReadable(gs + 0x4F8, 8) || *(int32_t *)(gs + 0x4F8) == 0 || *(int32_t *)(gs + 0x4FC) == 0)
    return false;
  gs[OFF_GS_WINNING_TEAM] = p1 > p2 ? 1 : p2 > p1 ? 2 : 3;
  return true;
}

// ---------------------------------------------------------------------------
// Kill detail for daily contracts
//
// mmogbrain counts the daily contracts (mmogbrain/daily_contracts.go), and
// many count only some kills: "Destroy Enemy Corvettes" (the destroyed ship's
// class), "Destroy Enemies with a Corvette" (the class the player flies). The
// match result carried only a kill count. Each kill is now recorded here --
// the destroyed ship's EYShipClass (pawn +0x940, read by 0x57BAE0) and the
// killer's ship's, by the killer's PlayerReplicationInfo -- and reported with
// the result as kl=victim.killer,... (ReportMatchResult).
#define OFF_PAWN_SHIP_CLASS 0x940
#define OFF_PC_PLAYER_STATE 0x3E0 // also defined with the match result below
#define KILL_LOG_MAX 64
struct KillLog {
  void *pri;
  int n;
  uint8_t victim[KILL_LOG_MAX], killer[KILL_LOG_MAX];
  uint8_t lastClass; // the last ship this player was seen in, see NoteShipClass
};
static KillLog g_killLogs[64] = {};
static SRWLOCK g_killLogLock = SRWLOCK_INIT;

// The player's slot, or a free one claimed for him. g_killLogLock held.
static KillLog *KillSlot(void *pri) {
  KillLog *slot = nullptr;
  for (auto &k : g_killLogs) {
    if (k.pri == pri) { slot = &k; break; }
    if (!slot && !k.pri) slot = &k;
  }
  if (slot)
    slot->pri = pri;
  return slot;
}

// A kill can be credited while the killer has no ship (he died first, and his
// damage or a late shot still counts), and class 0 matches no "with a ..."
// contract. The ship that did it is the last one he flew: noted when it is
// destroyed (every death passes through a Killed hook) and by the once-a-second
// ship sample (ClassTimeTick).
static void NoteShipClass(void *pri, uint8_t cls) {
  if (!pri || cls == 0)
    return;
  AcquireSRWLockExclusive(&g_killLogLock);
  if (KillLog *slot = KillSlot(pri))
    slot->lastClass = cls;
  ReleaseSRWLockExclusive(&g_killLogLock);
}

static bool SwitchOn(const char *envName, const char *markerFile);

// Diagnostic (2026-12-13): the HUD names a ship by 0x57B5C0 -- if the pawn
// has an object at +0x658, its ship class through 0x4E2DC0 ("COMMAND SHIP",
// "ASSAULT SHIP", "FIGHTER JET" for YSC_AI_CREEP_LARGE/MEDIUM/SMALL), else
// the pawn's object name, which players see as "VH_ONS_AITargetH_Paw"
// (report 2026-12-11). This logs what +0x658 holds on our Onslaught ships
// and, for comparison, on a player's or bot's ship, with the controller and
// its PlayerState, to decide how the ships can get their names.
#define OFF_PAWN_HUD_PRI 0x658
static const char *ObjClassName(void *obj) {
  if (!obj || !IsReadable(obj, sizeof(UObjectMin)))
    return "-";
  UObjectMin *c = (UObjectMin *)((UObjectMin *)obj)->Class;
  if (!c || !IsReadable(c, sizeof(UObjectMin)))
    return "?";
  const char *n = NameText(c->Name);
  return n ? n : "?";
}
static void LogHudNameState(const char *what, uint8_t *pawn) {
  __try {
    if (!pawn || !IsReadable(pawn + OFF_PAWN_HUD_PRI, 8) || !IsReadable(pawn + 0x940, 1))
      return;
    void *hud = *(void **)(pawn + OFF_PAWN_HUD_PRI);
    uint8_t *ctrl = IsReadable(pawn + 0x3F8, 8) ? *(uint8_t **)(pawn + 0x3F8) : nullptr; // APawn::Controller
    void *cps = (ctrl && IsReadable(ctrl + 0x3E0, 8)) ? *(void **)(ctrl + 0x3E0) : nullptr; // controller PlayerState
    Logf("hud name diag: %s pawn %p (%s) class %u, +0x658 %p (%s), controller %p (%s) player state %p (%s)%s", what,
         pawn, ObjClassName(pawn), pawn[0x940], hud, ObjClassName(hud), ctrl, ObjClassName(ctrl), cps,
         ObjClassName(cps), hud && hud == cps ? " = +0x658" : "");
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("hud name diag: %s pawn %p -- exception", what, pawn);
  }
}

static void RecordKill(void *killerCtrl, uint8_t victimClass) {
  uint8_t *kc = (uint8_t *)killerCtrl;
  if (!kc || !IsReadable(kc + OFF_PC_PLAYER_STATE, 8) || !IsReadable(kc + OFF_CONTROLLER_PAWN, 8))
    return;
  void *pri = *(void **)(kc + OFF_PC_PLAYER_STATE);
  uint8_t *kp = *(uint8_t **)(kc + OFF_CONTROLLER_PAWN);
  uint8_t killerClass = (kp && IsReadable(kp + OFF_PAWN_SHIP_CLASS, 1)) ? kp[OFF_PAWN_SHIP_CLASS] : 0;
  static LONG s_hudDiagKillers = 0;
  if (kp && InterlockedIncrement(&s_hudDiagKillers) <= 2)
    LogHudNameState("killer", kp);
  if (!pri)
    return;
  AcquireSRWLockExclusive(&g_killLogLock);
  KillLog *slot = KillSlot(pri);
  if (slot && slot->n < KILL_LOG_MAX) {
    slot->victim[slot->n] = victimClass;
    slot->killer[slot->n] = killerClass ? killerClass : slot->lastClass;
    slot->n++;
  }
  ReleaseSRWLockExclusive(&g_killLogLock);
}

// ---------------------------------------------------------------------------
// Seconds per ship class, for the Statistics screen (on; added 2026-10-15)
//
// YA_GetPlayerStatistics has DestroyerTimeSec .. CorvetteTimeSec, and nothing
// in this exe counts them (the TimeUseShipClass stats counter has no sender:
// the client's only YA_IncrementPlayerStatsCounter calls are Customize and
// FinishTutorial, 0x30FFA0/0x426740/0x54B690). So the players tick samples,
// once a second, the class of every human's current ship (controller +0x3C8
// -> pawn +0x940, as RecordKill reads it) and adds the elapsed time to it.
// No pawn (dead, in orbit) adds nothing. Reported with the result as
// ct=class.seconds,... (mmogbrain/match_statistics.go).
#define CLASS_TIME_MAX 21 // EYShipClass values 0..20
struct ClassTime {
  void *pri;
  DWORD ms[CLASS_TIME_MAX];
};
static ClassTime g_classTimes[64] = {};
static SRWLOCK g_classTimeLock = SRWLOCK_INIT;

static void AddClassTime(void *pri, uint8_t cls, DWORD ms) {
  if (!pri || cls == 0 || cls >= CLASS_TIME_MAX || ms == 0 || ms > 10000)
    return;
  AcquireSRWLockExclusive(&g_classTimeLock);
  ClassTime *slot = nullptr;
  for (auto &c : g_classTimes) {
    if (c.pri == pri) { slot = &c; break; }
    if (!slot && !c.pri) slot = &c;
  }
  if (slot) {
    slot->pri = pri;
    slot->ms[cls] += ms;
  }
  ReleaseSRWLockExclusive(&g_classTimeLock);
}

// The player's seconds per class as "class.seconds,..." into out.
static void TakeClassTime(void *pri, char *out, size_t outLen) {
  out[0] = 0;
  size_t o = 0;
  AcquireSRWLockExclusive(&g_classTimeLock);
  for (auto &c : g_classTimes) {
    if (c.pri != pri)
      continue;
    for (int i = 1; i < CLASS_TIME_MAX && o + 16 < outLen; ++i)
      if (c.ms[i] >= 1000)
        o += _snprintf_s(out + o, outLen - o, _TRUNCATE, "%s%d.%lu", o ? "," : "", i, (unsigned long)(c.ms[i] / 1000));
    c = ClassTime{};
    break;
  }
  ReleaseSRWLockExclusive(&g_classTimeLock);
}

// The player's kills as "victim.killer,..." into out.
static bool TakeKillLog(void *pri, char *out, size_t outLen) {
  out[0] = 0;
  size_t o = 0;
  AcquireSRWLockExclusive(&g_killLogLock);
  for (auto &k : g_killLogs) {
    if (k.pri != pri)
      continue;
    for (int i = 0; i < k.n && o + 12 < outLen; ++i)
      o += _snprintf_s(out + o, outLen - o, _TRUNCATE, "%s%u.%u", o ? "," : "", k.victim[i], k.killer[i]);
    k = KillLog{};
    break;
  }
  ReleaseSRWLockExclusive(&g_killLogLock);
  return true;
}

// ---------------------------------------------------------------------------
// MVP and Man Of The Day ribbons. Added 2026-10-15.
//
// Both are end-of-match scoring events (EYScoringEventID ManOfTheDay 41, MVP
// 42), and mmogbrain keeps every end-of-match event out of the host's table:
// with them in it, every match that reached EndMatch overflowed the host's
// stack (2026-09-28). So nobody ever earned either ribbon. The original texts:
//   MVP          "Player with most RP gathered total during the match"
//   ManOfTheDay  "Score the last kill that makes your team win."
// The mod adds them to the player's event counts (ev=) itself: MVP to the
// player with the most XP from scoring events at the match result. That is the
// game's own rule: its end-of-match scorer 0x3F12F0 sums XP pools 0 and 1 of
// each player controller's XP manager (0x3FB1C0) and keeps the first highest;
// THEORY: those pools are the events' XP and base XP. Until 2026-12-22 it went
// by m_score. Bots do not compete in the game either. Man Of The Day to the killer whose kill ends the match for his
// team (TDM family: the kill that reaches the kill limit; Onslaught: the kill
// that reaches the points target).
#define SCORING_EVENT_MAN_OF_THE_DAY 41
#define SCORING_EVENT_MVP 42
static void AddScoringEvent(void *pri, uint32_t event);

// The match-winning kill: killer's player state and team, if the killer is a
// player.
static void AwardManOfTheDay(void *killer, int winningTeam, const char *why) {
  uint8_t *kc = (uint8_t *)killer;
  if (!kc || !IsReadable(kc + OFF_PC_PLAYER_STATE, 8))
    return;
  uint8_t *pri = *(uint8_t **)(kc + OFF_PC_PLAYER_STATE);
  if (!IsReadable(pri, 0x941) || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo"))
    return;
  int team = pri[0x940]; // OFF_PRI_TEAM
  if (team != winningTeam) {
    Logf("ribbons: match-ending kill (%s) by team %d, winner %d -- no Man Of The Day", why, team, winningTeam);
    return;
  }
  AddScoringEvent(pri, SCORING_EVENT_MAN_OF_THE_DAY);
  Logf("ribbons: Man Of The Day -> player state %p (team %d, %s)", pri, team, why);
}

static void CeresOnShipKilled(void *victimPawn);

// Which kills count for the daily contracts (changed 2026-12-22). The game's
// kill scorer (0x3EEC70) credits a kill to the final blow AND to every player
// who did more than half of the ship's health in damage: each gets a
// CaptainKill event (ids 0-4, by tier difference) and +1 on the scoreboard.
// Only the final blow was recorded here, a third fewer than the scoreboard
// showed (15125 of 22744 in the results). The scorer runs inside the Killed
// call below, so while it runs each of its CaptainKill events is recorded
// (HookAssignScoringReward). THEORY: the original's contracts counted the
// scoreboard's kills too; no source says how.
#define SCORING_EVENT_CAPTAIN_KILL_LAST 4
static int g_killedShipClass = -1; // the ship whose Killed call is running
static void *g_killRecordedFor[16] = {};
static int g_killRecorded = 0;
static bool KillAlreadyRecorded(void *pri) {
  for (int i = 0; i < g_killRecorded; ++i)
    if (g_killRecordedFor[i] == pri)
      return true;
  return false;
}
static void *ControllerOfPRI(void *pri) {
  uint8_t *p = (uint8_t *)pri;
  uint8_t *c = IsReadable(p + 0xC8, 8) ? *(uint8_t **)(p + 0xC8) : nullptr; // AActor::Owner, OFF_ACTOR_OWNER
  return c && IsReadable(c + OFF_PC_PLAYER_STATE, 8) && *(void **)(c + OFF_PC_PLAYER_STATE) == pri ? c : nullptr;
}
static void OnCaptainKill(void *pri) {
  if (g_killedShipClass < 0 || g_killRecorded >= 16 || KillAlreadyRecorded(pri))
    return;
  void *ctrl = ControllerOfPRI(pri);
  if (!ctrl)
    return;
  g_killRecordedFor[g_killRecorded++] = pri;
  RecordKill(ctrl, (uint8_t)g_killedShipClass);
}

// The class of the ship being destroyed, read before the original Killed runs
// (it may destroy the pawn); -1 when this is no kill (no killer, or himself).
// Also notes it as the victim's last ship (see NoteShipClass).
static int KilledShipClass(void *killer, void *victimCtrl, void *victimPawn) {
  uint8_t *pawn = (uint8_t *)victimPawn, *vc = (uint8_t *)victimCtrl;
  if (!pawn || !IsReadable(pawn + OFF_PAWN_SHIP_CLASS, 1))
    return -1;
  if (vc && IsReadable(vc + OFF_PC_PLAYER_STATE, 8))
    NoteShipClass(*(void **)(vc + OFF_PC_PLAYER_STATE), pawn[OFF_PAWN_SHIP_CLASS]);
  return killer && killer != victimCtrl ? pawn[OFF_PAWN_SHIP_CLASS] : -1;
}

// The final blow, unless its CaptainKill event has recorded it already.
static void RecordFinalBlow(void *killer, int victimClass) {
  uint8_t *kc = (uint8_t *)killer;
  if (!IsReadable(kc + OFF_PC_PLAYER_STATE, 8) || !KillAlreadyRecorded(*(void **)(kc + OFF_PC_PLAYER_STATE)))
    RecordKill(killer, (uint8_t)victimClass);
}

// Set while the TDM Killed (0x375F30) runs its original, which calls the
// Multiplayer Killed (0x375850, call at 0x375FA4): that hook must then leave
// the recording to HookTdmKilled.
static int g_inTdmKilled = 0;

static void __fastcall HookTdmKilled(void *gameMode, void *killer, void *victimCtrl,
                                     void *victimPawn, void *damageType) {
  uint8_t *gm = (uint8_t *)gameMode;
  uint8_t *gs = nullptr;
  __try {
    CeresOnShipKilled(victimPawn); // before the original: the pawn is still whole
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ceres: EXCEPTION ending a collector's buffs");
  }
  __try {
    EscOnShipKilled(victimCtrl, victimPawn);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("escalation: EXCEPTION resetting a destroyed ship's level");
  }
  __try {
    gs = InvasionGameState(gm);
    if (gs) {
      if (g_ons.gm != gameMode) {
        memset(&g_ons, 0, sizeof(g_ons));
        g_ons.gm = gameMode;
        Logf("onslaught: match %p -- points rule armed (kill limit %d lifted, "
             "points to win %d)", gameMode, *(int32_t *)(gm + OFF_GM_KILLS_FOR_WINNING),
             *(int32_t *)(gs + OFF_GS_ONS_POINTS_TO_WIN));
      }
      // The deathmatch check runs inside the original call; keep it from
      // ending Onslaught on kills.
      *(int32_t *)(gm + OFF_GM_KILLS_FOR_WINNING) = ONS_KILL_LIMIT_OFF;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    gs = nullptr;
  }

  int32_t kills1 = 0, kills2 = 0;
  if (gs) {
    kills1 = *(int32_t *)(gs + OFF_GS_KILLS_T1);
    kills2 = *(int32_t *)(gs + OFF_GS_KILLS_T2);
  }

  // The assault and command ships are AI targets only while their kill is
  // scored (see SpawnOnslaughtAIShip): set the byte for the original's
  // AI-scoring route (victim vtable +0x7E0), clear it again after so the
  // game's ship-list removal on death runs for them.
  int victimSize = gs ? CreepSize(victimPawn) : -1;
  bool flagged = false;
  if (victimSize >= 1 && IsReadable((uint8_t *)victimPawn + OFF_PAWN_IS_AI_TARGET, 1) &&
      !((uint8_t *)victimPawn)[OFF_PAWN_IS_AI_TARGET]) {
    ((uint8_t *)victimPawn)[OFF_PAWN_IS_AI_TARGET] = 1;
    flagged = true;
  }
  // The destroyed ship's class, read before the original runs (it may
  // destroy the pawn). Kill detail for daily contracts, see RecordKill.
  // Team Elimination: the class of the ship lost, for TeOnShipKilled.
  int teVictimClass = -1, teVictimTeam = 0;
  __try {
    if (victimPawn && IsReadable((uint8_t *)victimPawn + OFF_PAWN_SHIP_CLASS, 1)) {
      teVictimClass = ((uint8_t *)victimPawn)[OFF_PAWN_SHIP_CLASS];
      teVictimTeam = ShipTeam(victimPawn);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  int victimClass = KilledShipClass(killer, victimCtrl, victimPawn);
  // Onslaught: a kill before the match has started (GameState +0x569 still 0)
  // scores nothing. The original Killed (0x375F30) checks only +0x56A (match
  // over), so it would count it.
  bool preMatch = gs && IsReadable(gs + OFF_GS_MATCH_RUNNING, 2) && !gs[OFF_GS_MATCH_RUNNING];
  if (preMatch)
    victimClass = -1; // no contract / kill-detail record either
  // Man Of The Day, TDM family: the original call ends the match when a
  // team's kills reach the game mode's m_killsForWinning (+0x9DC, via
  // 0x3685C0). Lifted to ONS_KILL_LIMIT_OFF in Onslaught, so it never fires
  // there (Onslaught is handled where its points end the match).
  int32_t limit = 0, before1 = 0, before2 = 0;
  uint8_t *tdmGS = nullptr;
  __try {
    if (killer && killer != victimCtrl && IsReadable(gm + OFF_GM_KILLS_FOR_WINNING, 4) &&
        IsReadable(gm + OFF_GM_GAMESTATE, 8)) {
      tdmGS = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
      limit = *(int32_t *)(gm + OFF_GM_KILLS_FOR_WINNING);
      if (tdmGS && IsReadable(tdmGS + OFF_GS_KILLS_T2, 4)) {
        before1 = *(int32_t *)(tdmGS + OFF_GS_KILLS_T1);
        before2 = *(int32_t *)(tdmGS + OFF_GS_KILLS_T2);
      } else {
        tdmGS = nullptr;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    tdmGS = nullptr;
  }
  g_killedShipClass = victimClass;
  g_killRecorded = 0;
  ++g_inTdmKilled;
  g_origTdmKilled(gameMode, killer, victimCtrl, victimPawn, damageType);
  --g_inTdmKilled;
  g_killedShipClass = -1;
  if (tdmGS && limit > 0 && limit < ONS_KILL_LIMIT_OFF) {
    __try {
      int32_t after1 = *(int32_t *)(tdmGS + OFF_GS_KILLS_T1);
      int32_t after2 = *(int32_t *)(tdmGS + OFF_GS_KILLS_T2);
      if (before1 < limit && after1 >= limit)
        AwardManOfTheDay(killer, 1, "kill limit");
      else if (before2 < limit && after2 >= limit)
        AwardManOfTheDay(killer, 2, "kill limit");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
  if (victimClass >= 0) {
    __try {
      RecordFinalBlow(killer, victimClass);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
  if (flagged) {
    // The original may have destroyed the pawn (its memory stays until the
    // GC runs, but it is not ours to assume); 2026-11-09.
    __try {
      ((uint8_t *)victimPawn)[OFF_PAWN_IS_AI_TARGET] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
  __try {
    TeOnKill(gameMode, killer != victimCtrl ? killer : nullptr, victimPawn, teVictimClass, teVictimTeam);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("te: EXCEPTION counting a kill for the round's ribbons");
  }
  __try {
    TeOnShipKilled(gameMode, victimCtrl, teVictimClass);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("te: EXCEPTION handling a lost ship");
  }

  if (!gs)
    return;
  if (preMatch) {
    __try {
      // Undo what the original just added (+1 per non-creep kill).
      *(int32_t *)(gs + OFF_GS_KILLS_T1) = kills1;
      *(int32_t *)(gs + OFF_GS_KILLS_T2) = kills2;
      static int s_logged = 0;
      if (s_logged++ < 20)
        Logf("onslaught: %s killed BEFORE the match started -- not counted (points stay T1 %d T2 %d)",
             ClassNameOf(victimPawn), OnslaughtPoints(gs, 1), OnslaughtPoints(gs, 2));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return;
  }
  __try {
    int size = CreepSize(victimPawn);
    // The assault ship and command ship are not creeps (no vtable +0x7E0),
    // so the deathmatch handler just counted them as a player kill. They
    // score as creeps only.
    if (size >= 0) {
      if (*(int32_t *)(gs + OFF_GS_KILLS_T1) > kills1)
        *(int32_t *)(gs + OFF_GS_KILLS_T1) = kills1;
      if (*(int32_t *)(gs + OFF_GS_KILLS_T2) > kills2)
        *(int32_t *)(gs + OFF_GS_KILLS_T2) = kills2;
    }
    int scorer = 0;
    if (size >= 0) {
      void *killerShip = (killer && IsReadable((uint8_t *)killer + OFF_CONTROLLER_PAWN, 8))
                             ? *(void **)((uint8_t *)killer + OFF_CONTROLLER_PAWN) : nullptr;
      scorer = ShipTeam(killerShip);
      int victimTeam = ShipTeam(victimPawn);
      if (scorer == 0 || scorer == victimTeam)
        scorer = victimTeam == 1 ? 2 : victimTeam == 2 ? 1 : 0;
      if (scorer) {
        g_ons.creeps[scorer - 1][size]++;
        *(int32_t *)(gs + OFF_GS_ONS_CREEP_KILLS + 4 * (3 * (scorer - 1) + size)) =
            g_ons.creeps[scorer - 1][size];
      }
    }
    int p1 = OnslaughtPoints(gs, 1), p2 = OnslaughtPoints(gs, 2);
    int perPlayer, perCreep[3], target;
    OnslaughtRules(gs, &perPlayer, perCreep, &target);
    Logf("onslaught: %s %s -> team %d | points T1 %d (kills %d) T2 %d (kills %d) / %d",
         size >= 0 ? (size == 0 ? "small creep" : size == 1 ? "mid creep" : "big creep") : "kill",
         ClassNameOf(victimPawn), size >= 0 ? scorer : 0, p1,
         *(int32_t *)(gs + OFF_GS_KILLS_T1), p2, *(int32_t *)(gs + OFF_GS_KILLS_T2), target);
    if (!g_ons.ended && (p1 >= target || p2 >= target)) {
      g_ons.ended = true;
      SetLeaderByPoints(gs, p1, p2);
      Logf("onslaught: team %d reached %d points (T1 %d, T2 %d) -- ending the match",
           p1 >= p2 ? 1 : 2, target, p1, p2);
      AwardManOfTheDay(killer, p1 >= p2 ? 1 : 2, "onslaught points");
      void **vt = *(void ***)gm;
      ((void(__fastcall *)(void *))vt[VT_GM_END_MATCH / 8])(gm);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("onslaught: EXCEPTION while counting a kill");
  }
}

// The leader/winner by points, not kills, in Onslaught. The original's
// "a team has no players" branches (+0x4F8/+0x4FC) are kept.
static void __fastcall HookDetermineLeader(void *gameMode) {
  g_origDetermineLeader(gameMode);
  __try {
    TeFixLeader((uint8_t *)gameMode);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  __try {
    uint8_t *gs = InvasionGameState((uint8_t *)gameMode);
    if (!gs || g_ons.gm != gameMode)
      return;
    uint8_t byKills = gs[OFF_GS_WINNING_TEAM];
    int p1 = OnslaughtPoints(gs, 1), p2 = OnslaughtPoints(gs, 2);
    if (SetLeaderByPoints(gs, p1, p2) && g_ons.ended && gs[OFF_GS_WINNING_TEAM] != byKills)
      Logf("onslaught: leader by points %d (T1 %d, T2 %d), was %d by kills",
           gs[OFF_GS_WINNING_TEAM], p1, p2, byKills);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// ---------------------------------------------------------------------------
// Onslaught AI ships
//
// Onslaught's fighters, assault ships and command ship never spawned: every
// kill in a live Onslaught match was a bot (2026-10-07). Verified in the exe
// and the cooked content the same day:
//   - The ships are VH_ONS_AITarget{L,M,H}_Pawn_BP (YCreepPawn). The map's
//     _Onslaught sublevel (loaded on our hosts) holds YCreepNavigationSpawn
//     actors ONS_AITarget{L,M,H}_InitialSpawn_T1/T2 and _Spawn_T1/T2:
//     m_spawnClass +0x428, m_spawnTeam +0x430 (EYTeam), m_beginMatchSpawnDelay
//     +0x434. Nothing in this exe reads them (only reflection refers to the
//     class) and YGameMode_Invasion adds no code to the deathmatch mode: the
//     spawner was server-build code.
//   - The spawn itself is in the exe: AYAICombatSceneManager::SpawnCreep
//     0x264B30 (this, UClass* creepClass, AActor* spawnAt -- its root
//     component's location and rotation --, uint8* team); server only, needs
//     a YCreepManager, respects the creep manager's per-team cap. The scene
//     manager comes from 0x2529E0 (no arguments).
//   - The rules are the game mode's own (GameInfo_Onslaught_BP): small creep
//     class +0xA58, max +0xA60 (12), respawn +0xA64 (2 s); mid +0xA68 / +0xA70
//     (6) / +0xA74 (8 s); big +0xA78, Veteran +0xA80, Legendary +0xA88, max
//     +0xA90 (1), respawn +0xA94 (180 s). The 2018 launch notes give the same
//     counts and the command ship's 180 s.
// So once a second, on an Onslaught host, this spawns the initial ships at the
// InitialSpawn points, then keeps each team at its maximum: a missing ship is
// respawned at a Spawn point once it has been missing for the respawn time.
// The first wave goes out when the MATCH starts (GameState +0x569, set by
// AYGameMode_Multiplayer::BeginBattle 0x367B30 via 0x367D50, after the pre-match
// countdown and the orbit teleport), plus the spawn points' own
// m_beginMatchSpawnDelay (+0x434; not set on any placed point, so the native
// default). Until 2026-11-18 it went out 20 s after the first game-mode tick,
// which is 50-120 s BEFORE the match starts: the fighters flew and died during
// the lineup, and their kills counted. Alive ships are counted from GObjects
// (class + team, not pending kill).
#define RVA_SPAWN_CREEP 0x264B30
#define RVA_COMBAT_SCENE_MANAGER 0x2529E0
#define RVA_GS_FLEET_TYPE 0x396C50        // as GetAISpawnTier reads it
#define OFF_CLASSPTR_CREEP_NAV_SPAWN 0x3E12298 // YCreepNavigationSpawn UClass*, once registered
#define OFF_CLASSPTR_CREEP_NAV 0x3E11A58       // YCreepNavigation UClass* (registration 0x6007C0)
#define OFF_SPAWN_CLASS 0x428
#define OFF_SPAWN_TEAM 0x430
#define OFF_SPAWN_BEGIN_DELAY 0x434 // YCreepNavigationSpawn::m_beginMatchSpawnDelay (float, seconds)
#define OFF_GM_ONS_SMALL_CLASS 0xA58
#define OFF_GM_ONS_MID_CLASS 0xA68
#define OFF_GM_ONS_BIG_CLASS 0xA78
#define ONS_FIRST_WAVE_DELAY_MS 20000
#define ONS_MIN_SHIP_GAP 3000.0f // GUESS: about an assault ship and a half
#define RF_CDO_OR_ARCHETYPE 0x30
#define OBJ_PENDING_KILL (1 << 29)
#define OBJ_UNREACHABLE (1 << 28)
// An object no scan may touch. Unreachable = the garbage collector has given
// it up and is freeing it (the engine's own GObjects loops test bit 28, e.g.
// 0xD147F0). The purge is spread over frames and frees in no useful order, so
// such an object can sit in the list with its CLASS already freed. Our scans
// tested pending kill only. THEORY: that is what stopped the cloak, focus fire
// and bot tactics checks (12 faults in 853 hosts, 2026-12-26). They came in
// bursts milliseconds apart because the handlers' "pause" (s_last = a time in
// the future) wrapped around in "now - s_last" and retried on the next frame.
#define OBJ_DEAD (OBJ_PENDING_KILL | OBJ_UNREACHABLE)

typedef void *(__fastcall *tSpawnCreep)(void *sceneMgr, void *cls, void *spawnAt, uint8_t *team);
typedef void *(__fastcall *tGetSceneManager)();
typedef uint8_t(__fastcall *tGsFleetType)(void *gs);

struct OnsSpawnPoint {
  void *actor;
  int size;  // 0 small, 1 mid, 2 big
  int team;  // 1 or 2
  bool initial;
};
struct OnsCreepState {
  void *gm;
  DWORD firstSeen;
  DWORD matchStartedAt; // first tick that saw GameState +0x569 (m_isMatchStarted); 0 until then
  bool firstWave;
  int nPoints;
  OnsSpawnPoint points[256];
  DWORD missingSince[2][3];
  DWORD lastScan;
  int spawned, failed;
};
static OnsCreepState g_onsCreeps = {};
static void *g_onsBigShip[2] = {}; // last seen command ship per team, for the position log
static void *g_onsMidShip[2] = {}; // last seen assault ship per team, likewise
static void *g_onsSmallShip[2] = {}; // a living fighter per team (smoke mode only)
// Where the living assault and command ships are, from the last count
// (CountOnslaughtCreeps) plus the ones spawned since.
struct OnsShipPos {
  float at[3];
  int size, team;
};
static OnsShipPos g_onsShipPos[32];
static int g_onsShipPosN = 0;
static void AddOnslaughtShipPos(void *actor, int size, int team) {
  uint8_t *comp = *(uint8_t **)((uint8_t *)actor + 0x198); // AActor::RootComponent
  if (g_onsShipPosN >= 32 || !comp || !IsReadable(comp + 0x160, 12))
    return;
  OnsShipPos &p = g_onsShipPos[g_onsShipPosN++];
  memcpy(p.at, comp + 0x160, sizeof(p.at));
  p.size = size;
  p.team = team;
}
// Distance from an actor to the nearest living assault or command ship.
static float OnslaughtShipGap(void *actor) {
  uint8_t *comp = *(uint8_t **)((uint8_t *)actor + 0x198);
  if (!comp || !IsReadable(comp + 0x160, 12))
    return 0.0f;
  const float *a = (const float *)(comp + 0x160);
  float best = 1e9f;
  for (int i = 0; i < g_onsShipPosN; ++i) {
    float dx = a[0] - g_onsShipPos[i].at[0], dy = a[1] - g_onsShipPos[i].at[1], dz = a[2] - g_onsShipPos[i].at[2];
    float d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (d < best)
      best = d;
  }
  return best;
}
// The two assault ships of one team that are closest together (-1: fewer than
// two), for the log.
static float ClosestAssaultShips(int team) {
  float best = -1.0f;
  for (int i = 0; i < g_onsShipPosN; ++i)
    for (int j = 0; j < i; ++j) {
      const OnsShipPos &a = g_onsShipPos[i], &b = g_onsShipPos[j];
      if (a.size != 1 || b.size != 1 || a.team != team || b.team != team)
        continue;
      float dx = a.at[0] - b.at[0], dy = a.at[1] - b.at[1], dz = a.at[2] - b.at[2];
      float d = sqrtf(dx * dx + dy * dy + dz * dz);
      if (best < 0.0f || d < best)
        best = d;
    }
  return best;
}
static void OnslaughtSmokeKills(uint8_t *gm); // with the TE bot helpers
static void *g_onsBigNav = nullptr; // the map's ONS_AITargetH_Navigation node, if any

static int SizeFromName(const char *n) {
  if (!n) return -1;
  if (strstr(n, "AITargetH")) return 2;
  if (strstr(n, "AITargetM")) return 1;
  if (strstr(n, "AITargetL")) return 0;
  return -1;
}

// The map's Onslaught spawn points, by their own names.
static void FindOnslaughtSpawnPoints() {
  OnsCreepState &st = g_onsCreeps;
  st.nPoints = 0;
  UObjectMin *cls = *(UObjectMin **)(g_base + OFF_CLASSPTR_CREEP_NAV_SPAWN);
  if (!cls)
    return;
  FUObjectArrayMin *arr = GObjects();
  if (!arr || !arr->Objects)
    return;
  UObjectMin *navCls = *(UObjectMin **)(g_base + OFF_CLASSPTR_CREEP_NAV);
  g_onsBigNav = nullptr;
  for (int i = 0; i < arr->NumElements && st.nPoints < 256; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (o && navCls && o->Class == navCls && !(o->Flags & RF_CDO_OR_ARCHETYPE) && !g_onsBigNav &&
        !(arr->Objects[i].Flags & OBJ_DEAD)) {
      const char *nn = NameText(o->Name);
      if (nn && strstr(nn, "AITargetH_Navigation"))
        g_onsBigNav = o;
      continue;
    }
    if (!o || o->Class != cls || (o->Flags & RF_CDO_OR_ARCHETYPE) ||
        (arr->Objects[i].Flags & OBJ_DEAD))
      continue;
    const char *n = NameText(o->Name);
    int size = SizeFromName(n);
    int team = ((uint8_t *)o)[OFF_SPAWN_TEAM];
    if (size < 0 || (team != 1 && team != 2))
      continue;
    OnsSpawnPoint &p = st.points[st.nPoints++];
    p.actor = o;
    p.size = size;
    p.team = team;
    p.initial = n && strstr(n, "Initial");
  }
}

// The class the game mode spawns for a size; the big one by fleet tier.
static void *OnslaughtCreepClass(uint8_t *gm, uint8_t *gs, int size, void *pointClass) {
  void *cls = nullptr;
  if (size == 0)
    cls = *(void **)(gm + OFF_GM_ONS_SMALL_CLASS);
  else if (size == 1)
    cls = *(void **)(gm + OFF_GM_ONS_MID_CLASS);
  else {
    uint8_t fleet = ((tGsFleetType)(g_base + RVA_GS_FLEET_TYPE))(gs);
    int off = fleet == 3 ? 0x10 : fleet == 2 ? 0x08 : 0;
    cls = *(void **)(gm + OFF_GM_ONS_BIG_CLASS + off);
    if (!cls)
      cls = *(void **)(gm + OFF_GM_ONS_BIG_CLASS);
  }
  return cls ? cls : pointClass;
}

// The NPC AI switch (verified 2026-10-08 in the exe; not yet verified live).
// The AYNPCAIController constructor (0x276EA0) sets byte +0xAFA to 1, and while
// it is set the controller's tick (0x2BA2A0) and its AI think timer callback
// (0x2B23B0) both return at once: no TickBehavior, no behaviour, no movement,
// no firing. Only 0x288AE0 clears it. That function also starts the think
// timer (+0xAD0, interval +0x830). The game calls it from its own NPC
// spawner (0x2693A0, at 0x26A36C) and from the game mode's NPC-spawned
// handler (vtable +0x978 = 0x378DE0), and only while the match runs
// (GameState +0x569). Our assault and command ships never got it. They were
// registered with behaviour ROUTE and sat still (host 2026-10-08 08:44). So
// once a second, while the match runs, any M/H ship whose controller is
// still halted gets it.
#define OFF_NPC_AI_HALTED 0xAFA
#define RVA_NPC_START_AI 0x288AE0
#define OFF_GS_MATCH_RUNNING 0x569
#define OFF_GS_MATCH_OVER 0x56A
typedef void(__fastcall *tNpcStartAI)(void *ctrl);
static bool ClassIsAncestor(UObjectMin *c, void *ancestor) {
  for (int depth = 0; c && ancestor && depth < 32; ++depth, c = *(UObjectMin **)((uint8_t *)c + 0x30))
    if (c == ancestor)
      return true;
  return false;
}
// ClassIsAncestor for an object out of a GObjects scan: one with a freed class
// is not a match, instead of ending the whole scan. A guard, not IsReadable: a
// syscall per object once froze a host for 90 s (below).
static __declspec(noinline) bool ObjectIsA(UObjectMin *o, void *ancestor) {
  __try {
    return ClassIsAncestor(o->Class, ancestor);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    static int s_n = 0;
    if (s_n < 5) {
      ++s_n;
      FUObjectArrayMin *arr = GObjects();
      int idx = -1, flags = 0;
      __try {
        idx = o->InternalIndex;
        if (arr && arr->Objects && idx >= 0 && idx < arr->NumElements)
          flags = arr->Objects[idx].Flags;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
      Logf("scan: skipped object %p, its class is unreadable (index %d, item flags 0x%X)", o, idx, flags);
    }
    return false;
  }
}

#define OFF_PAWN_STATE 0x941 // 0x57BD10: 2 dying, 3 dead
// Alive Onslaught ships by team and size: instances of the creep classes the
// game mode and the spawn points name, not pending kill. Compared by class
// pointer: a name lookup per object costs syscalls (IsReadable), and a
// GObjects scan doing that per object once froze a host for 90 s (README).
static void CountOnslaughtCreeps(uint8_t *gm, uint8_t *gs, int alive[2][3]) {
  memset(alive, 0, sizeof(int) * 6);
  g_onsShipPosN = 0;
  void *cls[16];
  int csize[16], nc = 0;
  auto add = [&](void *c, int size) {
    if (!c || nc >= 16) return;
    for (int i = 0; i < nc; ++i)
      if (cls[i] == c) return;
    cls[nc] = c;
    csize[nc++] = size;
  };
  add(*(void **)(gm + OFF_GM_ONS_SMALL_CLASS), 0);
  add(*(void **)(gm + OFF_GM_ONS_MID_CLASS), 1);
  for (int v = 0; v < 3; ++v)
    add(*(void **)(gm + OFF_GM_ONS_BIG_CLASS + 8 * v), 2);
  for (int i = 0; i < g_onsCreeps.nPoints; ++i)
    add(*(void **)((uint8_t *)g_onsCreeps.points[i].actor + OFF_SPAWN_CLASS), g_onsCreeps.points[i].size);
  FUObjectArrayMin *arr = GObjects();
  if (!arr || !arr->Objects || nc == 0)
    return;
  for (int i = 0; i < arr->NumElements; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD))
      continue;
    for (int c = 0; c < nc; ++c) {
      if (o->Class == cls[c]) {
        int team = ((uint8_t *)o)[OFF_SHIP_TEAM];
        // A wreck is no ship (2026-12-22): it stays in the world for ~15 s
        // (pawn state 2 dying / 3 dead, as in HavocCountAliveEnemies), and
        // counting it started the respawn interval that late: kill to respawn
        // was 17.9 / 24.2 / 196 s (median) for intervals of 2 / 8 / 180 s.
        if (IsReadable((uint8_t *)o + OFF_PAWN_STATE, 1) &&
            (((uint8_t *)o)[OFF_PAWN_STATE] == 2 || ((uint8_t *)o)[OFF_PAWN_STATE] == 3))
          break;
        if (team == 1 || team == 2) {
          alive[team - 1][csize[c]]++;
          if (csize[c] >= 1)
            AddOnslaughtShipPos(o, csize[c], team);
          {
            static void *s_hudDiagSeen[16];
            static int s_hudDiagN = 0;
            bool seen = false;
            for (int k = 0; k < s_hudDiagN; ++k)
              seen = seen || s_hudDiagSeen[k] == o;
            if (!seen && s_hudDiagN < 16) {
              s_hudDiagSeen[s_hudDiagN++] = o;
              LogHudNameState(csize[c] == 2 ? "command ship" : csize[c] == 1 ? "assault ship" : "fighter", (uint8_t *)o);
            }
          }
          ReportFarAway((uint8_t *)o, "onslaught ship");
          if (csize[c] >= 1 && gs && gs[OFF_GS_MATCH_RUNNING] && !gs[OFF_GS_MATCH_OVER]) {
            uint8_t *ctrl = *(uint8_t **)((uint8_t *)o + 0x3F8); // APawn::Controller
            if (ctrl && IsReadable(ctrl + OFF_NPC_AI_HALTED, 1) && ctrl[OFF_NPC_AI_HALTED] &&
                ClassIsAncestor(((UObjectMin *)ctrl)->Class, *(void **)(g_base + 0x3E18DE0))) {
              ((tNpcStartAI)(g_base + RVA_NPC_START_AI))(ctrl);
              Logf("onslaught creeps: %s %p -- controller %p AI started (+0xAFA %d)",
                   csize[c] == 2 ? "command ship" : "assault ship", o, ctrl, ctrl[OFF_NPC_AI_HALTED]);
            }
          }
          if (csize[c] == 2)
            g_onsBigShip[team - 1] = o;
          else if (csize[c] == 1)
            g_onsMidShip[team - 1] = o;
          else
            g_onsSmallShip[team - 1] = o;
        }
        break;
      }
    }
  }
}

// The fault address of a caught exception, for the log.
static int CaptureFault(EXCEPTION_POINTERS *ep, uintptr_t *at) {
  *at = ep && ep->ExceptionRecord ? (uintptr_t)ep->ExceptionRecord->ExceptionAddress : 0;
  return EXCEPTION_EXECUTE_HANDLER;
}

// AActor::SpawnCollisionHandlingMethod (+0x179, registration 0x141D57F40) on
// the class default object, which SpawnCreep's default spawn parameters fall
// back to. The assault ships were refused at their spawn points ("Couldn't
// spawn Pawn of type VH_ONS_AITargetM_Pawn_BP_C at ONS_AITargetM_Spawn_T2_n",
// host 2026-10-07 23:41) -- the engine's answer when a spawn collides and the
// method says not to. 2 = AdjustIfPossibleButAlwaysSpawn. GUESS: the original
// server spawned them with its own parameters; this is the CDO-side
// equivalent. Once per class.
#define OFF_ACTOR_SPAWN_COLLISION 0x179
#define SPAWN_ADJUST_BUT_ALWAYS 2
static void AllowCreepSpawnWhenColliding(void *cls) {
  static void *s_done[16];
  static int s_n = 0;
  for (int i = 0; i < s_n; ++i)
    if (s_done[i] == cls)
      return;
  if (s_n >= 16)
    return;
  s_done[s_n++] = cls;
  FUObjectArrayMin *arr = GObjects();
  if (!arr || !arr->Objects)
    return;
  for (int i = 0; i < arr->NumElements; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (o && o->Class == cls && (o->Flags & 0x10)) { // RF_ClassDefaultObject
      uint8_t was = ((uint8_t *)o)[OFF_ACTOR_SPAWN_COLLISION];
      ((uint8_t *)o)[OFF_ACTOR_SPAWN_COLLISION] = SPAWN_ADJUST_BUT_ALWAYS;
      const char *n = NameText(((UObjectMin *)cls)->Name);
      Logf("onslaught creeps: %s spawn collision handling %d -> %d", n ? n : "?", was, SPAWN_ADJUST_BUT_ALWAYS);
      return;
    }
  }
}

// The assault ship and command ship are NOT creeps. VH_ONS_AITargetL (the
// fighter) is a YCreepPawn with m_creepAIController; AITargetM/H are ordinary
// AI ships with APawn::AIControllerClass (+0x3D8, ..._Behavior_YAICtrl_BP), and
// SpawnCreep faulted on every one of them at 0x264E4C, walking the class chain
// of creep-only field +0xCB8 (host 2026-10-07 23:50): the actor was left half
// made -- an icon and a hitbox, no ship (operator). For them this does what
// SpawnCreep does without the creep part: UWorld::SpawnActor 0x1A0C8D0 at the
// spawn point's transform (root component +0x198: rotation quat +0x150,
// location +0x160, quat -> rotator 0xC40250), SetTeam 0x5961C0, then the
// pawn's own APawn::SpawnDefaultController (vtable +0x6B0; exec thunk
// 0x1EB9560 jumps there), and a net update (+0x580), as SpawnCreep ends.
#define RVA_WORLD_SPAWN_ACTOR 0x1A0C8D0
#define RVA_SPAWN_PARAMS_CTOR 0x1CD1780
#define RVA_PAWN_SET_TEAM 0x5961C0
#define RVA_QUAT_TO_ROTATOR 0xC40250
#define OFF_ACTOR_ROOT_COMPONENT 0x198
#define OFF_COMP_WORLD_ROT 0x150
#define OFF_COMP_WORLD_LOC 0x160
#define VT_ACTOR_GET_WORLD 0x108
#define VT_PAWN_SPAWN_DEFAULT_CONTROLLER 0x6B0
#define OFF_PAWN_CONTROLLER 0x3F8            // APawn::Controller
#define OFF_PAWN_AI_CONTROLLER_CLASS 0x3D8   // APawn::AIControllerClass
#define OFF_NPC_BEHAVIOUR_STATE 0xA38        // EYCombatSceneBehavior the scene spawn resets
#define YCSB_NONE 0x14
#define VT_CONTROLLER_POSSESS 0x640          // AController::Possess (as 0x26A096 / SpawnCreep)
#define VT_CONTROLLER_POSSESS2 0x668         // called right after it in both
typedef void(__fastcall *tPossess)(void *ctrl, void *pawn);
#define OFF_CLASSPTR_NPC_AI_CONTROLLER 0x3E18DE0 // UClass* owning m_spawnActor
#define OFF_NPC_SPAWN_ACTOR 0x9EC            // TWeakObjectPtr<AActor> m_spawnActor
#define OFF_NAV_NEXT_ARRAY 0x3E8             // YCreepNavigation next points (weak)
#define OFF_NAV_NEXT_COUNT 0x3F0
#define RVA_WEAK_PTR_SET 0xD64B60            // TWeakObjectPtr = UObject*
#define RVA_WEAK_PTR_GET 0xD6AD50            // TWeakObjectPtr -> UObject*
typedef void(__fastcall *tWeakSet)(void *weak, void *obj);
typedef void *(__fastcall *tWeakGet)(void *weak);
typedef void *(__fastcall *tSpawnActor)(void *world, void *cls, const float *loc, const float *rot, void *params);
typedef void *(__fastcall *tSpawnParamsCtor)(void *params);
typedef void(__fastcall *tPawnSetTeam)(void *pawn, uint8_t *team);
typedef float *(__fastcall *tQuatToRot)(const float *quat, float *rot);
typedef void *(__fastcall *tGetWorld)(void *actor);
typedef void(__fastcall *tActorVoidFn)(void *actor);

// Why the assault and command ships sat still (verified 2026-10-08 from the
// cooked Blueprints and the exe; not yet verified live):
//   - Their controllers (VH_ONS_AITarget{M,H}_Behavior_YAICtrl_BP, decoded from
//     the Kismet bytecode) move the ship ONLY through the combat scene manager:
//     TickBehavior -> RouteStart = cast<YCreepNavigation>(m_spawnActor) ->
//     combatManager.ReplacePawnNPCBehaviours(pawn, [{m_behaviorTime -1,
//     m_behaviorType ROUTE (16), m_newControlValues RouteController (None),
//     m_location RouteStart, m_targetActor GetNPCId(pawn)}], false). The
//     combat manager is GetPlayerController(0).GetCombatManager() (thunk
//     0x74FFA0 -> the scene manager singleton 0x2529E0).
//   - And only when m_runBehaviourTree is set; otherwise it draws "Behavior
//     Tree Disabled". m_runBehaviourTree is the controller byte +0x780 (its
//     reflection setter 0x786BE0), which the scene manager sets when it spawns
//     an NPC (0x2693A0: = !entry+0xA0) and nothing else did for ours.
//   - ReplacePawnNPCBehaviours (exec 0x76F2D0 -> 0x2600E0) does nothing unless
//     GetNPCId (0x254360) finds the pawn in the scene manager's NPC table
//     (+0x3C0 data, +0x3C8 count, 0xA8-byte entries, weak pawn at +0x8C):
//     ours were never in it, so it returned -1.
// So this registers the ship the way the scene manager's own NPC spawn does
// (0x2693A0 ~0x26A096): AddNPCSpawn (0x23A280, the native behind the
// AddNPCSpawn UFunction) with the pawn class (+0x20), spawn point (+0x30) and
// team (+0x38); then the instanced flag (+0x88 = 1, so the scene manager's own
// tick never spawns the entry again) and the weak pawn (+0x8C), the
// controller's scene index (+0xAAC) and max ability tier +0xAB0 (= entry+0x10), behaviour state
// YCSB_NONE (+0xA38), m_runBehaviourTree; then the ROUTE behaviour the
// Blueprint itself asks for, through ReplaceNPCBehaviours (0x25FE80: stores
// the behaviours, sets +0x780, NextBehaviour 0x28E340, register 0x254990).
// The scene manager's NPC info actor: GiveNpcInfoActor below, command ships
// only. NOT done (left for evidence): it also calls the level script's
// OnNPCSpawned (0x572220) and the game mode's vtable +0x978.
#define RVA_SCENE_ADD_NPC_SPAWN 0x23A280     // (sceneMgr, FYNPCSpawn*) -> id
#define RVA_SCENE_REPLACE_NPC_BEHAVIOURS 0x25FE80 // (sceneMgr, id, TArray* by value, bool)
#define RVA_FMEMORY_MALLOC 0xC06B70          // (size, align); GMalloc vtable +0x10
#define OFF_SCENE_NPCS 0x3C0                 // TArray<FYNPCSpawn> data; count +0x3C8
#define OFF_SCENE_NPCS_COUNT 0x3C8
#define OFF_SCENE_RANDOM_CLASS 0x418         // AddNPCSpawn replaces +0x20 with a random class when set
#define NPC_SPAWN_SIZE 0xA8
#define OFF_NPCSPAWN_MAX_TIER 0x10           // int, AddNPCSpawn's default 5; the scene spawn copies it to ctrl +0xAB0
#define OFF_NPCSPAWN_PAWN_CLASS 0x20
#define OFF_NPCSPAWN_SPAWN_POINT 0x30
#define OFF_NPCSPAWN_TEAM 0x38
#define OFF_NPCSPAWN_INSTANCED 0x88
#define OFF_NPCSPAWN_PAWN 0x8C               // TWeakObjectPtr<APawn>
#define OFF_NPC_RUN_BEHAVIOUR_TREE 0x780
#define OFF_NPC_SCENE_INDEX 0xAAC
#define OFF_NPC_MAX_TIER 0xAB0               // max ability tier: possess caps m_fireAbilities by it (0x2FF860)
#define ONS_NPC_MAX_TIER 5                   // AddNPCSpawn's default, as above
#define YCSB_ROUTE 16
#define BEHAVIOUR_DATA_SIZE 0x28             // FYCombatSceneBehaviorData (0x702345)
typedef int(__fastcall *tSceneAddNpcSpawn)(void *scene, void *spawn);
typedef void(__fastcall *tSceneReplaceBehaviours)(void *scene, int id, void *behaviours, uint8_t keepTree);
typedef void *(__fastcall *tFMemoryMalloc)(size_t size, uint32_t align);
struct TArrayRaw {
  void *data;
  int32_t num, max;
};

static bool ClassIsA(UObjectMin *c, void *ancestor) {
  for (; c && ancestor; c = *(UObjectMin **)((uint8_t *)c + OFF_USTRUCT_SUPER))
    if (c == ancestor)
      return true;
  return false;
}

// Returns the scene NPC id, or -1.
static int RegisterOnslaughtNPC(void *pawn, void *ctrl, void *cls, void *routeStart, int team) {
  uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  if (!scene)
    return -1;
  // AddNPCSpawn's own defaults (exec thunk 0x73FAE0).
  alignas(16) uint8_t spawn[NPC_SPAWN_SIZE] = {};
  *(float *)(spawn + 0x5C) = 10.0f;
  *(float *)(spawn + 0x9C) = -1.0f;
  *(int32_t *)(spawn + 0x8C) = -1; // weak pointers: index -1 = null
  *(int32_t *)(spawn + 0x94) = -1;
  *(int32_t *)(spawn + OFF_NPCSPAWN_MAX_TIER) = ONS_NPC_MAX_TIER;
  *(void **)(spawn + OFF_NPCSPAWN_PAWN_CLASS) = cls;
  *(void **)(spawn + OFF_NPCSPAWN_SPAWN_POINT) = routeStart;
  spawn[OFF_NPCSPAWN_TEAM] = (uint8_t)team;
  uint8_t randomClass = scene[OFF_SCENE_RANDOM_CLASS];
  scene[OFF_SCENE_RANDOM_CLASS] = 0;
  int id = ((tSceneAddNpcSpawn)(g_base + RVA_SCENE_ADD_NPC_SPAWN))(scene, spawn);
  scene[OFF_SCENE_RANDOM_CLASS] = randomClass;
  if (id < 0 || id >= *(int32_t *)(scene + OFF_SCENE_NPCS_COUNT))
    return -1;
  uint8_t *entry = *(uint8_t **)(scene + OFF_SCENE_NPCS) + (size_t)id * NPC_SPAWN_SIZE;
  entry[OFF_NPCSPAWN_INSTANCED] = 1;
  ((tWeakSet)(g_base + RVA_WEAK_PTR_SET))(entry + OFF_NPCSPAWN_PAWN, pawn);
  uint8_t *c = (uint8_t *)ctrl;
  *(int32_t *)(c + OFF_NPC_SCENE_INDEX) = id;
  *(int32_t *)(c + OFF_NPC_MAX_TIER) = *(int32_t *)(entry + OFF_NPCSPAWN_MAX_TIER);
  c[OFF_NPC_BEHAVIOUR_STATE] = YCSB_NONE;
  c[OFF_NPC_RUN_BEHAVIOUR_TREE] = 1;
  // The Blueprint's ROUTE, now, so the ship moves even if its BeginPlay found
  // no player controller to take the combat manager from. The callee takes
  // the array by value and frees it (FMemory::Free 0xBFC9C0).
  uint8_t *b = (uint8_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))(BEHAVIOUR_DATA_SIZE, 0);
  if (b) {
    memset(b, 0, BEHAVIOUR_DATA_SIZE);
    *(float *)(b + 0x00) = -1.0f;              // m_behaviorTime
    b[0x08] = YCSB_ROUTE;                      // m_behaviorType
    *(void **)(b + 0x10) = nullptr;            // m_newControlValues (RouteController, unset in the BP)
    *(void **)(b + 0x18) = routeStart;         // m_location
    *(int32_t *)(b + 0x20) = id;               // m_targetActor (the BP passes GetNPCId(pawn))
    TArrayRaw arr = {b, 1, 1};
    ((tSceneReplaceBehaviours)(g_base + RVA_SCENE_REPLACE_NPC_BEHAVIOURS))(scene, id, &arr, 0);
  }
  return id;
}

// Diagnostic (2026-10-29): the command ship's controller logs ~1,450 "fail
// ability index=0/2 : ability set to trigger inexistent pawn ability
// index=-1" per match (VH_ONS_AITargetH_Behavior_YAICtrl_BP, host logs
// 2026-10-28). Its m_fireAbilities (controller +0x860, count +0x868, 0xD0 per
// entry: +0x08 pawn ability index, +0x10 ability class) lists the Interceptor,
// Bomber and Fighter jet launchers and the armor buff. The controller's
// possess (vtable +0x668, 0x295840) hands those classes to the pawn's ability
// manager (pawn +0x888) through 0x259DC0 -- unless controller +0x4FC is set,
// and 0x259DC0 itself only acts when the manager's owner (+0x160) has Role
// (+0x148) 3. The manager's instances: +0xF8, count +0x100 (0x24F9A0).
#define OFF_PAWN_ABILITY_MANAGER 0x888
#define OFF_NPC_FIRE_ABILITIES 0x860
#define NPC_FIRE_ABILITY_SIZE 0xD0
static void LogNpcAbilities(const char *when, void *pawn, void *ctrl) {
  __try {
    uint8_t *p = (uint8_t *)pawn, *c = (uint8_t *)ctrl;
    uint8_t *mgr = p ? *(uint8_t **)(p + OFF_PAWN_ABILITY_MANAGER) : nullptr;
    uint8_t *owner = mgr ? *(uint8_t **)(mgr + 0x160) : nullptr;
    char buf[640];
    int n = 0;
    if (mgr) {
      int cnt = *(int32_t *)(mgr + 0x100);
      void **inst = *(void ***)(mgr + 0xF8);
      for (int i = 0; i < cnt && i < 8 && n < 300; ++i)
        n += snprintf(buf + n, sizeof(buf) - n, "%s%s", i ? "," : "", inst && inst[i] ? ClassNameOf(inst[i]) : "null");
    }
    if (n == 0)
      n = snprintf(buf, sizeof(buf), "none");
    n += snprintf(buf + n, sizeof(buf) - n, " | fire list:");
    int fc = c ? *(int32_t *)(c + OFF_NPC_FIRE_ABILITIES + 8) : 0;
    uint8_t *fe = c ? *(uint8_t **)(c + OFF_NPC_FIRE_ABILITIES) : nullptr;
    for (int i = 0; fe && i < fc && i < 8 && n < (int)sizeof(buf) - 80; ++i) {
      uint8_t *e = fe + (size_t)i * NPC_FIRE_ABILITY_SIZE;
      void *ac = *(void **)(e + 0x10);
      const char *an = ac ? NameText(((UObjectMin *)ac)->Name) : nullptr;
      n += snprintf(buf + n, sizeof(buf) - n, " [%d] %s -> %d", i, an ? an : "null", *(int32_t *)(e + 8));
    }
    Logf("onslaught abilities (%s): %s %p manager %p owner %p role %d, controller +0x4FC %d +0x710 %p; "
         "pawn abilities %d: %s", when, ClassNameOf(pawn), pawn, mgr, owner,
         owner ? owner[0x148] : -1, c ? c[0x4FC] : -1, c ? *(void **)(c + 0x710) : nullptr,
         mgr ? *(int32_t *)(mgr + 0x100) : -1, buf);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("onslaught abilities (%s): EXCEPTION reading %p", when, pawn);
  }
}

// Points each m_fireAbilities entry (+0x08) at the pawn ability of its own
// class (+0x10). The fire code (0x2AA9D0) uses +0x08 as the pawn's ability
// slot as it stands while controller +0x710 is null, as on these ships, and
// the cooked values are slot 0 for all four command ship entries
// (VH_ONS_AITargetH_Behavior_YAICtrl_BP) and -1 for the assault ship's
// (..._AITargetM_Parent_...): every command ship entry would trigger the
// Interceptor launcher, every assault ship entry nothing. Possess's own
// lookup (0x288A10 over controller +0x870) only fills that list in the
// data-asset case (+0x710 set). Returns how many entries got a slot.
static int ResolveNpcFireAbilities(void *pawn, void *ctrl) {
  uint8_t *mgr = *(uint8_t **)((uint8_t *)pawn + OFF_PAWN_ABILITY_MANAGER);
  if (!mgr)
    return 0;
  int cnt = *(int32_t *)(mgr + 0x100);
  void **inst = *(void ***)(mgr + 0xF8);
  int fc = *(int32_t *)((uint8_t *)ctrl + OFF_NPC_FIRE_ABILITIES + 8);
  uint8_t *fe = *(uint8_t **)((uint8_t *)ctrl + OFF_NPC_FIRE_ABILITIES);
  int found = 0;
  for (int i = 0; fe && i < fc; ++i) {
    uint8_t *e = fe + (size_t)i * NPC_FIRE_ABILITY_SIZE;
    void *ac = *(void **)(e + 0x10);
    int slot = -1;
    for (int k = 0; ac && inst && k < cnt; ++k)
      if (inst[k] && ((UObjectMin *)inst[k])->Class == ac) {
        slot = k;
        break;
      }
    *(int32_t *)(e + 8) = slot;
    found += slot >= 0;
  }
  return found;
}

// The command ship's name. Players read "VH_ONS_AITargetH_Paw" on its name
// plate (operator, 2026-12-22): the label function 0x57B5C0 writes "COMMAND
// SHIP" for ship class 0x1D only while the pawn has an info actor in the
// replicated m_NPCState (+0x658), else the pawn's object name. The scene
// manager's NPC spawn creates that actor (0x2693A0, 0x26A234..0x26A328); ours
// skipped it. This is that code: a YNPCReplicationInfo owned by the
// controller, named after the controller's NPC name (FText +0x6A8), with the
// pawn's loadout id (+0x934), loadout data (+0x8C8) and ship class (+0x940).
// As there, its team (+0x668) stays 0: the scoreboard (0x44ABB0) and the team
// counts (0x384F80) take teams 1 and 2 only.
// The assault ship needs none: its Blueprint sets m_bIsCreep (+0x950), and
// AYPawn::InitHud (0x57CD40) gives a creep no name plate.
#define RVA_NPC_REPINFO_STATIC_CLASS 0x603600 // (package name) -> UClass*
#define RVA_COPY_NPC_LOADOUT_DATA 0x237A70    // (dst, src), deep copy
#define VT_PLAYERSTATE_SET_NAME_TEXT 0x5E8    // (this, const FText *)
#define OFF_NPC_CTRL_NAME_TEXT 0x6A8
#define OFF_NPC_PRI_LOADOUT_ID 0x4B0
#define OFF_NPC_PRI_LOADOUT_DATA 0x4B8
#define OFF_NPC_PRI_SHIP_CLASS 0x4C0
#define OFF_NPC_PRI_TEAM 0x668
#define OFF_PAWN_LOADOUT_ID 0x934
#define OFF_PAWN_LOADOUT_DATA 0x8C8
typedef void *(__fastcall *tNpcInfoClass)(const wchar_t *package);
typedef void(__fastcall *tCopyLoadoutData)(void *dst, const void *src);
typedef void(__fastcall *tSetNameText)(void *self, const void *text);
static void GiveNpcInfoActor(void *world, uint8_t *pawn, uint8_t *ctrl) {
  if (*(void **)(pawn + OFF_PAWN_HUD_PRI))
    return;
  alignas(16) uint8_t params[0x80] = {};
  ((tSpawnParamsCtor)(g_base + RVA_SPAWN_PARAMS_CTOR))(params);
  *(void **)(params + 0x10) = ctrl; // Owner
  params[0x28] = 1;                 // SpawnCollisionHandlingOverride: AlwaysSpawn
  *(uint32_t *)(params + 0x2C) |= 0x40; // RF_Transient
  void *cls = ((tNpcInfoClass)(g_base + RVA_NPC_REPINFO_STATIC_CLASS))(L"/Script/DreadGame");
  uint8_t *info =
      (uint8_t *)((tSpawnActor)(g_base + RVA_WORLD_SPAWN_ACTOR))(world, cls, nullptr, nullptr, params);
  if (!info) {
    Logf("onslaught names: no info actor for %p, its spawn failed", pawn);
    return;
  }
  ((tSetNameText)(*(void ***)info)[VT_PLAYERSTATE_SET_NAME_TEXT / 8])(info, ctrl + OFF_NPC_CTRL_NAME_TEXT);
  *(int32_t *)(info + OFF_NPC_PRI_LOADOUT_ID) = *(int32_t *)(pawn + OFF_PAWN_LOADOUT_ID);
  ((tCopyLoadoutData)(g_base + RVA_COPY_NPC_LOADOUT_DATA))(info + OFF_NPC_PRI_LOADOUT_DATA,
                                                          pawn + OFF_PAWN_LOADOUT_DATA);
  info[OFF_NPC_PRI_SHIP_CLASS] = pawn[OFF_PAWN_SHIP_CLASS];
  *(void **)(pawn + OFF_PAWN_HUD_PRI) = info;
  Logf("onslaught names: command ship %p got info actor %p (%s), ship class %u, team %u", pawn, info,
       ObjClassName(info), pawn[OFF_PAWN_SHIP_CLASS], info[OFF_NPC_PRI_TEAM]);
}

static void *SpawnOnslaughtAIShip(uint8_t *gm, void *cls, void *at, int team, bool bigShip) {
  uint8_t *comp = *(uint8_t **)((uint8_t *)at + OFF_ACTOR_ROOT_COMPONENT);
  if (!comp)
    return nullptr;
  float quat[4], loc[3], rot[3] = {0, 0, 0};
  memcpy(quat, comp + OFF_COMP_WORLD_ROT, sizeof(quat));
  memcpy(loc, comp + OFF_COMP_WORLD_LOC, sizeof(loc));
  ((tQuatToRot)(g_base + RVA_QUAT_TO_ROTATOR))(quat, rot);
  void *world = ((tGetWorld)(*(void ***)gm)[VT_ACTOR_GET_WORLD / 8])(gm);
  if (!world)
    return nullptr;
  alignas(16) uint8_t params[0x80] = {};
  ((tSpawnParamsCtor)(g_base + RVA_SPAWN_PARAMS_CTOR))(params);
  void *pawn = ((tSpawnActor)(g_base + RVA_WORLD_SPAWN_ACTOR))(world, cls, loc, rot, params);
  if (!pawn)
    return nullptr;
  uint8_t t = (uint8_t)team;
  ((tPawnSetTeam)(g_base + RVA_PAWN_SET_TEAM))(pawn, &t);
  // Mark it an AI target. The kill handler (0x375850) sends a kill to the
  // game mode's AI-ship scoring -- scoring manager vtable +0x208 -> the
  // Invasion handler 0x415AF0 ("Invasion ScoringEvent - Kill AI!!!"), which
  // picks AITargetH/M/L by the victim's class against the game mode's own
  // creep classes (+0xA78/+0xA80/+0xA88, +0xA68, +0xA58) -- only when the
  // victim's YPawn vtable +0x7E0 is true, and that is just the byte at
  // +0x950 (0x57FD70, m_bIsCreep). Fighters have it, and so does the assault
  // ship's Blueprint (read from the cooked file 2026-12-22); the command
  // ship's does not, so destroying one scored nothing (operator,
  // 2026-10-08) although the handler names their classes: the server that
  // spawned them set it.
  // NOT set here any more (2026-10-08): it is set only for the kill itself,
  // in HookTdmKilled. As an AI target the ship was never registered in the
  // game's list of ships (0x57FF20 adds only pawns whose +0x7E0 is false; the
  // death/destroy removals 0x571500/0x575970 skip them too), and that list is
  // where the Onslaught bots' GetCommandShip (0x28BDA0: ship class 0x1D,
  // YSC_AI_CREEP_LARGE) looks. Every bot got None ("Accessed None" floods from
  // VH_ONS_ScoutLightStandard_Behavior TickBehaviorPerception, host logs
  // 2026-10-08) and had no objective. Off, the ship is also in the scene
  // manager's ship list that turrets (CAPITALSHIP) and the AI perceive.
  void **vt = *(void ***)pawn;
  // The controller, set up the way the combat scene manager sets up the NPC
  // ships it spawns (0x2693A0, around 0x26A096): spawn the pawn's
  // AIControllerClass (+0x3D8), set its m_spawnActor (TWeakObjectPtr +0x9EC)
  // and m_runBehaviourTree, possess (vtable +0x640, then +0x668), then
  // register it with the scene manager (RegisterOnslaughtNPC above). Two
  // earlier versions skipped the registration ("these ships belong to no
  // scene") and every assault ship and command ship sat still (host
  // 2026-10-08 00:51, operator): the Blueprint's only move order goes through
  // the scene manager's NPC table.
  // m_spawnActor is the spawn point itself, as the scene manager sets it
  // (entry +0x30), when it is a YCreepNavigation -- the Blueprint casts it to
  // one to start its ROUTE from; else the spawn point's first next-navigation
  // point (+0x3E8 weak array, count +0x3F0).
  void *ctrl = *(void **)((uint8_t *)pawn + OFF_PAWN_CONTROLLER);
  bool hadController = ctrl != nullptr;
  if (!ctrl) {
    void *ctrlCls = *(void **)((uint8_t *)pawn + OFF_PAWN_AI_CONTROLLER_CLASS);
    if (ctrlCls) {
      alignas(16) uint8_t cparams[0x80] = {};
      ((tSpawnParamsCtor)(g_base + RVA_SPAWN_PARAMS_CTOR))(cparams);
      ctrl = ((tSpawnActor)(g_base + RVA_WORLD_SPAWN_ACTOR))(world, ctrlCls, loc, rot, cparams);
    }
  }
  if (!ctrl) {
    Logf("onslaught creeps: %p got no controller (no AIControllerClass, or its spawn failed)", pawn);
  } else {
    bool isNpc = ClassIsA(((UObjectMin *)ctrl)->Class, *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER));
    void *navCls = *(void **)(g_base + OFF_CLASSPTR_CREEP_NAV);
    void *nav = nullptr;
    int next = *(int32_t *)((uint8_t *)at + OFF_NAV_NEXT_COUNT);
    if (ClassIsA(((UObjectMin *)at)->Class, navCls))
      nav = at;
    else if (next > 0)
      nav = ((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(*(void **)((uint8_t *)at + OFF_NAV_NEXT_ARRAY));
    else if (bigShip && g_onsBigNav)
      // GUESS: a command ship spawn point that is no navigation point and has
      // no next point; the map's command-ship route node is where it heads.
      nav = g_onsBigNav;
    if (isNpc) {
      ((tWeakSet)(g_base + RVA_WEAK_PTR_SET))((uint8_t *)ctrl + OFF_NPC_SPAWN_ACTOR, nav ? nav : at);
      ((uint8_t *)ctrl)[OFF_NPC_BEHAVIOUR_STATE] = YCSB_NONE;
      ((uint8_t *)ctrl)[OFF_NPC_RUN_BEHAVIOUR_TREE] = 1;
      // The max ability tier, BEFORE possess, as the scene spawn writes it
      // (0x26A0CD, then vtable +0x640). Possess (+0x668, 0x295840) gives the
      // pawn its m_fireAbilities classes and then caps each entry's class by
      // this tier (UYBlueprintLibrary::GetCappedByTierAbility 0x2FF860). At
      // the controller's default 0 the cap asks for "T0" abilities, which do
      // not exist (one does: AB_AS_Per_Tur_Off_Ability_T0_BP_C), so the
      // entries' classes became null. The command ship then never found the
      // pawn ability its entries name -- ~1,450 "fail ability index=0/2 :
      // ability set to trigger inexistent pawn ability index=-1" per match --
      // and never launched its Interceptors and Fighters (host logs
      // 2026-10-28; smoke host 2026-10-29: the pawn itself does get the four
      // abilities, the entries are what was emptied). Registration set the
      // same value after possess, too late.
      *(int32_t *)((uint8_t *)ctrl + OFF_NPC_MAX_TIER) = ONS_NPC_MAX_TIER;
    }
    void **cvt = *(void ***)ctrl;
    ((tPossess)cvt[VT_CONTROLLER_POSSESS / 8])(ctrl, pawn);
    ((tPossess)cvt[VT_CONTROLLER_POSSESS2 / 8])(ctrl, pawn);
    if (isNpc) {
      __try {
        ResolveNpcFireAbilities(pawn, ctrl);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("onslaught abilities: EXCEPTION resolving the fire list of %p", pawn);
      }
    }
    LogNpcAbilities("after possess", pawn, ctrl);
    int npcId = -1;
    if (isNpc && nav)
      npcId = RegisterOnslaughtNPC(pawn, ctrl, cls, nav, team);
    if (isNpc && bigShip) {
      __try {
        GiveNpcInfoActor(world, (uint8_t *)pawn, (uint8_t *)ctrl);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("onslaught names: EXCEPTION 0x%08X giving %p its info actor", GetExceptionCode(), pawn);
      }
    }
    const char *an = NameText(((UObjectMin *)at)->Name);
    const char *nn = nav ? NameText(((UObjectMin *)nav)->Name) : nullptr;
    const char *cn = NameText(((UObjectMin *)ctrl)->Class->Name);
    Logf("onslaught creeps: %p controller %s (%s, %s), spawn point %s (%d next); route start %s; "
         "scene NPC id %d, behaviour %d, run tree %d",
         pawn, cn ? cn : "?", hadController ? "auto-possessed" : "spawned here",
         isNpc ? "NPC" : "NOT an NPC controller", an ? an : "?", next, nav ? (nn ? nn : "?") : "NONE", npcId,
         ((uint8_t *)ctrl)[OFF_NPC_BEHAVIOUR_STATE], ((uint8_t *)ctrl)[OFF_NPC_RUN_BEHAVIOUR_TREE]);
  }
  ((tActorVoidFn)vt[0x580 / 8])(pawn); // AActor::ForceNetUpdate (VT_ACTOR_FORCE_NET_UPDATE)
  return pawn;
}

static bool SpawnOnslaughtCreep(uint8_t *gm, uint8_t *gs, int team, int size, bool initialOnly) {
  OnsCreepState &st = g_onsCreeps;
  int cand[256], nc = 0;
  for (int i = 0; i < st.nPoints; ++i) {
    OnsSpawnPoint &p = st.points[i];
    if (p.team == team && p.size == size && p.initial == initialOnly)
      cand[nc++] = i;
  }
  if (nc == 0)
    for (int i = 0; i < st.nPoints; ++i)
      if (st.points[i].team == team && st.points[i].size == size)
        cand[nc++] = i;
  if (nc == 0)
    return false;
  int pick = cand[rand() % nc];
  float gap = -1.0f;
  if (size == 1) {
    // Assault ships of both teams fly one closed route at the same speed, and
    // a map has 7 or 9 points per team spread evenly along it (all 12
    // Onslaught maps, read 2026-12-23). Picked at random, two or three of a
    // team's six took the same point 8-16 s apart, or one came out where
    // another was passing, and they stayed on top of each other for the rest
    // of the match (operator's screenshot, Highlands 2026-12-23; also
    // reported 2026-12-02, when spacing them in time was not enough). So take
    // the point farthest from every living assault and command ship; the first
    // one is random. GUESS: how the original server chose is not known.
    int from = rand() % nc;
    for (int i = 0; i < nc; ++i) {
      int c = cand[(from + i) % nc];
      float d = OnslaughtShipGap(st.points[c].actor);
      if (d > gap) {
        gap = d;
        pick = c;
      }
    }
    if (gap < ONS_MIN_SHIP_GAP) // no room now; the caller tries again
      return false;
  }
  OnsSpawnPoint &p = st.points[pick];
  void *scene = ((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  if (!scene) {
    if (st.failed++ < 3)
      Logf("onslaught creeps: no AYAICombatSceneManager in the world; cannot spawn");
    return false;
  }
  void *cls = OnslaughtCreepClass(gm, gs, size, *(void **)((uint8_t *)p.actor + OFF_SPAWN_CLASS));
  if (!cls)
    return false;
  uint8_t t = (uint8_t)team;
  const char *cn = NameText(((UObjectMin *)cls)->Name);
  const char *pn = NameText(((UObjectMin *)p.actor)->Name);
  AllowCreepSpawnWhenColliding(cls);
  void *pawn = nullptr;
  uintptr_t faultAt = 0;
  __try {
    pawn = size == 0 ? ((tSpawnCreep)(g_base + RVA_SPAWN_CREEP))(scene, cls, p.actor, &t)
                     : SpawnOnslaughtAIShip(gm, cls, p.actor, team, size == 2);
  } __except (CaptureFault(GetExceptionInformation(), &faultAt)) {
    if (st.failed++ < 40)
      Logf("onslaught creeps: EXCEPTION at exe+0x%llX spawning %s for team %d at %s",
           (unsigned long long)(faultAt - g_base), cn ? cn : "?", team, pn ? pn : "?");
    return false;
  }
  if (pawn) {
    st.spawned++;
    if (size == 2)
      ++*(int32_t *)(gs + OFF_GS_ONS_BIG_SPAWNS + 4 * (team - 1));
    if (size >= 1)
      AddOnslaughtShipPos(pawn, size, team);
    Logf("onslaught creeps: spawned %s for team %d at %s -> %p%s", cn ? cn : "?", team, pn ? pn : "?", pawn,
         size == 2 ? " (command ship spawn notice)" : "");
    if (size == 1)
      Logf("onslaught creeps: assault ship point %d of %d, nearest other ship %.0f away", pick, nc, gap);
  } else if (st.failed++ < 20) {
    Logf("onslaught creeps: SpawnCreep returned null (%s, team %d, at %s)", cn ? cn : "?", team, pn ? pn : "?");
  }
  return pawn != nullptr;
}

// Diagnostics for "turrets, bots and the AI ships never target each other"
// (operator report 2026-10-08). Verified in the exe, the candidates all come
// from the combat scene manager. Its tick (0x2693A0) rebuilds three lists from
// the world's pawns every +0x3FC seconds:
//   - +0x448/+0x450: ships that are not AI targets (vtable +0x7E0) and alive
//     (+0x4E8);
//   - +0x458/+0x460: AI targets whose controller is no YFighterDroneAIController
//     -- the fighters, assault ships and command ships;
//   - +0x468/+0x470: fighter drones.
// Turrets (0x272490) cycle them by their m_targetShipTypes (+0x540: the
// support auto gun has CAPITALSHIP, CREEP, JET -- all three). The AI's candidate
// pass (0x2C6180) drops pawns whose state byte +0x941 (0x57BD10) is 2 or 3.
// This logs the list sizes, how many of list 2 are the mod's ships, and each
// sampled ship's state, so one match shows which step drops them.
static void LogTargetLists() {
  uint8_t *sm = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  if (!sm || !IsReadable(sm + 0x448, 0x30))
    return;
  int n[3] = {*(int32_t *)(sm + 0x450), *(int32_t *)(sm + 0x460), *(int32_t *)(sm + 0x470)};
  int ours = 0, oursShips = 0, states[4] = {0, 0, 0, 0};
  uint8_t *ships = *(uint8_t **)(sm + 0x448);
  if (ships && n[0] > 0 && n[0] < 4096 && IsReadable(ships, (size_t)n[0] * 8))
    for (int i = 0; i < n[0]; ++i) {
      uint8_t *p = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(ships + (size_t)i * 8);
      if (p && CreepSize(p) >= 1)
        ++oursShips;
    }
  uint8_t *data = *(uint8_t **)(sm + 0x458);
  if (data && n[1] > 0 && n[1] < 4096 && IsReadable(data, (size_t)n[1] * 8))
    for (int i = 0; i < n[1]; ++i) {
      uint8_t *p = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * 8);
      if (!p || !IsReadable(p + OFF_PAWN_STATE, 1))
        continue;
      if (CreepSize(p) >= 0)
        ++ours;
      int st = p[OFF_PAWN_STATE];
      if (st >= 0 && st < 4)
        ++states[st];
    }
  Logf("onslaught targets: scene manager lists ships %d (%d assault/command ships) / AI targets %d (%d Onslaught "
       "ships; states 0:%d 1:%d 2:%d 3:%d) / drones %d", n[0], oursShips, n[1], ours, states[0], states[1], states[2],
       states[3], n[2]);
}

// The creep manager's own population cap. AYCreepManager (the global at
// exe+0x3E04CC0, getter 0x28D620, the one SpawnCreep 0x264BFE asks) is built
// by its native constructor 0x275BA0 with m_maxCreepsPerTeam +0x3C0 = 8,
// m_maxCreeps +0x3C8 = 16 (both teams together) and the cull switch +0x3CC = 1
// (alt limits +0x3D4/+0x3D8 = 15/30 are what SpawnCreep's check 0x27D740 uses
// while +0x420 is set). Nothing in this exe writes them again, and Onslaught's
// own numbers (GameInfo_Onslaught_BP smallMax +0xA60 = 12 per team) never
// reach the manager. Its tick (0x2A2AD0, block 0x2A2BBC-0x2A2CB6) counts the
// managed ships that are not dead (pawn +0x4E8) and, above +0x3C8, picks the
// one with the highest float +0x17C (strictly greater, so on a tie the first
// in its list) and calls 0x28A700 on its controller. That starts a 2 s
// self-destruct timer (+0x740 0.25 + +0x744 1.75 into +0x734); the
// controller's tick (0x2A17C0 via 0x2A5DB0) then hands the ship a lethal
// TakeDamage (0x2A1B97): killer none, plain DamageType, no enemy needed.
// 12 + 12 fighters are 24 > 16, so eight were culled one per 2 s right after
// the first wave, and every top-up respawn (the newest ship, so the highest
// +0x17C, which reads the same 22.025 on all of a wave) was culled again 2 s
// after it spawned. Smoke 2026-11-18, no players: 24 T1 fighter deaths per
// minute, T2 none (the first wave is one list, T1 first, equal keys), every one
// with killer none, ages 2.1/4.1/6.1.. s, then 2.007 s for respawns; live host
// logs: ~2850 of ~3500 small-creep kill gaps exactly 2 s. The original server
// must have sized the manager from the game mode; this does the same: the
// per-team cap is twice the mode's small-creep maximum, the total two teams of
// that. Twice, since 2026-12-23: SpawnCreep's check (0x27D740) counts every
// ship still in the manager's list, wrecks too (a wreck stays ~15 s), while
// CountOnslaughtCreeps has not counted them since 2026-12-22. With the cap at
// the maximum, every fighter respawn after its 2 s was refused until the wreck
// was gone: refused spawns per match went from a median of 0 to 114 (190
// matches before, 55 after) and kill to respawn was still 16.5 s (median)
// against 17.8. Only the mod spawns
// fighters and it keeps the LIVING ones at the maximum, and the tick's cull
// counts the living, so the larger cap adds no ships and culls none.
// Assault and command ships are not managed (SpawnActor path) and unaffected.
#define RVA_CREEP_MANAGER 0x28D620
#define OFF_CM_MAX_PER_TEAM 0x3C0
#define OFF_CM_MAX_TOTAL 0x3C8
static void FitCreepManager(int perTeam) {
  uint8_t *m = (uint8_t *)((tGetSceneManager)(g_base + RVA_CREEP_MANAGER))();
  if (!m || !IsReadable(m + OFF_CM_MAX_PER_TEAM, 0x10))
    return;
  int32_t *pt = (int32_t *)(m + OFF_CM_MAX_PER_TEAM), *tot = (int32_t *)(m + OFF_CM_MAX_TOTAL);
  int want = 2 * perTeam; // room for the wrecks of a whole wave
  if (*pt == want && *tot == 2 * want)
    return;
  Logf("onslaught creeps: creep manager %p caps per team %d / total %d -> %d / %d (%d living ships a team plus their "
       "wrecks)", m, *pt, *tot, want, 2 * want, perTeam);
  *pt = want;
  *tot = 2 * want;
}

static void OnslaughtCreepTick(uint8_t *gm) {
  __try {
    uint8_t *gs = InvasionGameState(gm);
    if (!gs)
      return;
    OnsCreepState &st = g_onsCreeps;
    DWORD now = GetTickCount();
    if (st.gm != gm) {
      memset(&st, 0, sizeof(st));
      st.gm = gm;
      st.firstSeen = now;
    }
    if (g_ons.gm == gm && g_ons.ended)
      return;
    if (IsReadable(gs + OFF_GS_WINNING_TEAM_FINAL, 1) && gs[OFF_GS_WINNING_TEAM_FINAL] != 0)
      return; // the match has a result
    // Smoke only (dn_host_onslaught_smoke.txt): start the match with nobody
    // joined, as the Conquest and TE smoke switches do, so the AI of the
    // ships spawned below starts (0x288AE0 runs only while the match does).
    // 20 s after the first tick, as before.
    static void *s_smoke = nullptr;
    if (s_smoke != gm && !gs[OFF_GS_MATCH_RUNNING] && now - st.firstSeen >= ONS_FIRST_WAVE_DELAY_MS &&
        SwitchOn("DN_HOST_ONSLAUGHT_SMOKE", "dn_host_onslaught_smoke.txt")) {
      s_smoke = gm;
      Logf("onslaught: SMOKE -- starting match %p with nobody joined", gm);
      ((void(__fastcall *)(void *))(*(void ***)gm)[0x660 / 8])(gm);
      ((void(__fastcall *)(void *, char))(g_base + 0x380F70))(gs, 1);
    }
    // Nothing spawns, and no kill counts, until the match has started: the
    // players are in orbit (lineup / ship selection) during the pre-match
    // countdown. The original's own NPC AI waits for the same flag
    // (0x378DE0 / 0x288AE0, see NpcAiStartTick).
    if (!IsReadable(gs + OFF_GS_MATCH_RUNNING, 2) || !gs[OFF_GS_MATCH_RUNNING] || gs[OFF_GS_MATCH_OVER])
      return;
    if (!st.matchStartedAt) {
      st.matchStartedAt = now;
      // Fresh scores for the match: nothing before this point may have counted.
      int zero[2] = {0, 0}, creepKills = 0;
      if (g_ons.gm == gm) {
        for (int t = 0; t < 2; ++t)
          for (int k = 0; k < 3; ++k) {
            creepKills += g_ons.creeps[t][k];
            g_ons.creeps[t][k] = 0;
          }
      }
      for (int i = 0; i < 6; ++i)
        *(int32_t *)(gs + OFF_GS_ONS_CREEP_KILLS + 4 * i) = 0;
      for (int t = 0; t < 2; ++t)
        *(int32_t *)(gs + OFF_GS_ONS_BIG_SPAWNS + 4 * t) = 0;
      zero[0] = *(int32_t *)(gs + OFF_GS_KILLS_T1);
      zero[1] = *(int32_t *)(gs + OFF_GS_KILLS_T2);
      *(int32_t *)(gs + OFF_GS_KILLS_T1) = 0;
      *(int32_t *)(gs + OFF_GS_KILLS_T2) = 0;
      Logf("onslaught: match %p STARTED (GameState +0x569) %lu ms after the first game-mode tick; scores reset "
           "(had %d creep kills, ship kills T1 %d T2 %d)", gm, (unsigned long)(now - st.firstSeen), creepKills,
           zero[0], zero[1]);
    }
    if (st.nPoints == 0 || now - st.lastScan > 30000) {
      st.lastScan = now;
      int before = st.nPoints;
      FindOnslaughtSpawnPoints();
      if (st.nPoints != before)
        Logf("onslaught creeps: %d spawn points on this map", st.nPoints);
      if (st.nPoints == 0)
        return;
    }
    if (!st.firstWave && st.nPoints > 0) {
      // m_beginMatchSpawnDelay of the initial points (seconds, native default; 0 unless set).
      float delay = 0.0f;
      for (int i = 0; i < st.nPoints; ++i)
        if (st.points[i].initial && IsReadable((uint8_t *)st.points[i].actor + OFF_SPAWN_BEGIN_DELAY, 4)) {
          float d = *(float *)((uint8_t *)st.points[i].actor + OFF_SPAWN_BEGIN_DELAY);
          if (d > delay && d <= 60.0f)
            delay = d;
        }
      if (now - st.matchStartedAt < (DWORD)(delay * 1000.0f))
        return;
    }
    int maxN[3] = {*(int32_t *)(gm + 0xA60), *(int32_t *)(gm + 0xA70), *(int32_t *)(gm + 0xA90)};
    int every[3] = {*(int32_t *)(gm + 0xA64), *(int32_t *)(gm + 0xA74), *(int32_t *)(gm + 0xA94)};
    const int defMax[3] = {12, 6, 1}, defEvery[3] = {2, 8, 180};
    for (int k = 0; k < 3; ++k) {
      if (maxN[k] <= 0 || maxN[k] > 64) maxN[k] = defMax[k];
      if (every[k] <= 0 || every[k] > 600) every[k] = defEvery[k];
    }
    FitCreepManager(maxN[0]);
    int alive[2][3];
    CountOnslaughtCreeps(gm, gs, alive);
    if (s_smoke == gm && now - st.matchStartedAt > 30000)
      OnslaughtSmokeKills(gm);
    static DWORD s_lastCountLog = 0;
    if (now - s_lastCountLog > 15000) {
      s_lastCountLog = now;
      Logf("onslaught creeps: alive T1 %d/%d/%d T2 %d/%d/%d (small/mid/big); spawned %d, failed %d",
           alive[0][0], alive[0][1], alive[0][2], alive[1][0], alive[1][1], alive[1][2], st.spawned, st.failed);
      Logf("onslaught creeps: closest two assault ships of a team: T1 %.0f, T2 %.0f", ClosestAssaultShips(1),
           ClosestAssaultShips(2));
      for (int i = 0; i < 4; ++i) {
        int t = i & 1, big = i < 2;
        uint8_t *ship = (uint8_t *)(big ? g_onsBigShip[t] : g_onsMidShip[t]);
        uint8_t *comp = (ship && alive[t][big ? 2 : 1] > 0) ? *(uint8_t **)(ship + 0x198) : nullptr;
        uint8_t *ctrl = ship ? *(uint8_t **)(ship + OFF_PAWN_CONTROLLER) : nullptr;
        int behaviour = ctrl && IsReadable(ctrl + OFF_NPC_BEHAVIOUR_STATE, 1) ? ctrl[OFF_NPC_BEHAVIOUR_STATE] : -1;
        if (comp && IsReadable(comp + 0x160, 12))
          Logf("onslaught creeps: %s T%d %p at (%.0f, %.0f, %.0f), behaviour %d, state %d, ai target %d, team %d, "
               "controller %p", big ? "command ship" : "assault ship", t + 1, ship,
               *(float *)(comp + 0x160), *(float *)(comp + 0x164), *(float *)(comp + 0x168), behaviour,
               ship[OFF_PAWN_STATE], ship[OFF_PAWN_IS_AI_TARGET], ship[OFF_SHIP_TEAM], ctrl);
        if (comp && big)
          LogNpcAbilities("status", ship, ctrl);
      }
      LogTargetLists();
    }
    if (!st.firstWave) {
      st.firstWave = true;
      // The fighters all at once; the assault and command ships ONE per team,
      // the rest through the top-up below at the mode's own interval (+0xA74,
      // 8 s for assault ships). A log line names a point without
      // its number (Glacier has 7 per team, not one), and with
      // AllowCreepSpawnWhenColliding six ships were spawned in the same
      // 60 ms (host log 2026-12-02 22:13:53). The operator saw "3 assault
      // ships stacked on my team"; that team's six stayed alive all match,
      // while the enemy's, destroyed and respawned one by one every 8 s,
      // looked fine -- so the stack is (inferred, not measured) ships spawned
      // inside each other that never got free. Spawned one at a time, each
      // clears the point first: on a smoke host (Glacier, 2026-12-02) the
      // six came 8-9 s apart and the tracked one flew its route.
      Logf("onslaught creeps: first wave (max small %d / mid %d / big %d per team; mid/big one per team now, "
           "the rest every %d / %d s)", maxN[0], maxN[1], maxN[2], every[1], every[2]);
      for (int t = 1; t <= 2; ++t)
        for (int k = 0; k < 3; ++k) {
          int want = k == 0 ? maxN[k] : (alive[t - 1][k] < 1 && maxN[k] > 0 ? 1 : 0);
          for (int n = k == 0 ? alive[t - 1][k] : 0; n < want; ++n)
            if (!SpawnOnslaughtCreep(gm, gs, t, k, true))
              break;
          // the top-up's clock starts now, so the second one follows after
          // the interval, not on the next tick
          st.missingSince[t - 1][k] = now;
        }
      return;
    }
    for (int t = 1; t <= 2; ++t)
      for (int k = 0; k < 3; ++k) {
        DWORD &since = st.missingSince[t - 1][k];
        if (alive[t - 1][k] >= maxN[k]) {
          since = 0;
          continue;
        }
        if (!since) {
          since = now;
          continue;
        }
        if (now - since >= (DWORD)every[k] * 1000) {
          SpawnOnslaughtCreep(gm, gs, t, k, false);
          since = now; // the next missing one waits its own respawn time
        }
      }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("onslaught creeps: EXCEPTION 0x%08X in the spawner tick", GetExceptionCode());
  }
}

// ---------------------------------------------------------------------------
// Conquest score
//
// No Conquest match on our hosts ever ended: all 10 TER host logs up to
// 2026-10-08 ran until the reaper killed them (one 25 min), none reached
// ClientStartEndOfMatchTransition.
//
// The rules (Grey Box, "Game Update Preview: Conquest Mode", 2018-04-13):
// "Every 10 seconds the percentage of overall territory each team controls is
// added to their Score ... The first team to 2,500 points wins!" The cooked
// GameMode_TER_BP agrees: m_scoreForWinning 2500, and the Territory mode's own
// m_scoringTerritorySecuredUpdateTime 10.
//
// Verified 2026-10-08 (raw .text scan, leaf functions included):
//   - GameMode_TER_BP is YGameMode_Territory (size 0xA30) <- the capture-points
//     mode (0xA10): m_scoreForWinning +0x9F0 (int), m_territoryScoreMultiplier
//     +0x9F4 (float), m_territoryScoreThreshold +0x9F8 (int),
//     m_scoreUpdateInterval +0xA0C (int, 9), m_scoringTerritorySecuredUpdateTime
//     +0xA10 (float, 10). Territory overrides nothing but its destructor.
//   - GameState_TER_BP is YGameState_TER <- YGameState_CapturePointsGame:
//     the team scores m_currentTicketCountT1/T2 +0x1E08/+0x1E0C (int, the HUD's
//     scores and voice lines read them), m_scoreForWinning +0x1E10 (int),
//     m_currentTerritoryT1/T2 +0x1E80/+0x1E84 (int, the HUD's % bar;
//     getters 0x3968C0/0x3968D0, OnRep 0x38F4F0).
//   - NOTHING writes those five GameState fields but the constructors, and
//     nothing reads the game mode's score target or intervals: the scoring was
//     server-build code, like Onslaught's.
//   - What the exe DOES do server-side is the territory itself: the GameState
//     tick (0x3AAB90, GameState_TER vtable slot 122, runs while gs+0x569 &&
//     !gs+0x56A) rebuilds a per-tile influence map from its influence sources
//     (0x3ACB60: gs+0x1FE8, 0x40-byte entries -> AYTerritoryVolume query
//     0x5AEC50 -> merge 0x38DFE0) into gs+0x1EF8, a TMap<uint32 tile,
//     {float T1, float T2}> (0x18-byte set elements; sparse-array Num +0x08,
//     NumFree +0x34, allocation bits inline +0x10 / heap +0x20). Its per-ship
//     pass (0x394A30) gives a tile to team 2 when T1 <= T2 (and T1+T2 > 0),
//     else team 1, and divides by the volume's grid size (m_gameVolume
//     gs+0x2030, floats +0x40C x +0x410).
// So once a second this counts the map's tiles per team the way 0x394A30
// does, writes each team's percentage of the whole grid to the GameState, and
// every m_scoringTerritorySecuredUpdateTime seconds adds it to the team's
// score; at m_scoreForWinning it sets the winner (+0x4E8) and calls EndMatch
// (vtable +0x668), as the Onslaught rule does.
//
// WHICH map (corrected 2026-10-28, verified in the exe): the tick keeps FOUR
// tile maps, all TMap<uint32 tile, {float T1, float T2}> with the layout above:
//   +0x1EF8 the capture points' influence (0x3ACB60, rebuilt on every owner
//           change through the capture point's vtable +0x5F0 = 0x536510 --
//           but from each source's OWN team copy, which only 0x3A2610
//           updates; corrected 2026-10-29, see SyncPointOwner),
//   +0x1F48 the ships' claims (GatherShipTerritoryData, one ship per tick:
//           a ship's tile counts only where no capture point already gives
//           it to the ship's team or a stronger influence holds it -- the
//           patch notes' "enemy ships ... negate a portion of their claim"),
//   +0x1F98 the links (0x38FAB0 + 0x3944C0, when m_bAllowTerritoryLinking
//           gs+0x1E2F -- 1 from the constructor; GameState_TER_BP sets
//           m_linkingRangeMulti / m_linkingBonusRadiusMulti 1.5 and
//           m_linkBreakingRadius 6000),
//   +0x1EA8 the TERRITORY: once every ship has been gathered, 0x3AAB90 clears
//           it, copies the point map in (0x38C030), adds each link tile that
//           beats it, and adds the ship map (0x385670, source gs+0x1F48 at
//           0x3AB15F). It keeps that until the next pass.
// Until 2026-10-28 this counted the point map plus each ship's +0x858, which
// misses every link tile, and took a team's percentage as its share of the
// CLAIMED tiles (an operator choice, 2026-10-08, made when the whole-grid
// share of those counts moved too slowly). The original is the whole grid:
// the patch notes' "percentage of overall territory", and the HUD
// (UI_TER_HUD_WBP) draws a neutral-area bar between the teams'
// (m_neutralAreaScoreBarWidget), so the two need not add up to 100. (The
// claimed-share alternative was removed 2026-11-01; it was never used live.)
// GUESS: the multiplier is applied when the designers set one (> 0), else 1
// (GameMode_TER_BP sets none, so the field reads 0: as a factor nobody would
// ever score); the threshold is "a team must hold more than this % to score";
// percentages round to nearest. m_scoreUpdateInterval (9) is not used: the
// patch notes' 10 s is the Territory mode's own field.
#define YGMT_TER 6                        // host log "type 6" on ?game=TER
#define OFF_GM_TER_SCORE_FOR_WINNING 0x9F0
#define OFF_GM_TER_SCORE_MULTIPLIER 0x9F4
#define OFF_GM_TER_SCORE_THRESHOLD 0x9F8
#define OFF_GM_TER_SCORE_INTERVAL 0xA10
#define OFF_GS_TER_SCORE_T1 0x1E08
#define OFF_GS_TER_SCORE_T2 0x1E0C
#define OFF_GS_TER_SCORE_FOR_WINNING 0x1E10
#define OFF_GS_TER_TERRITORY_T1 0x1E80
#define OFF_GS_TER_TERRITORY_T2 0x1E84
#define OFF_GS_TER_TILE_MAP 0x1EF8      // capture points' influence
#define OFF_GS_TER_TERRITORY_MAP 0x1EA8 // points + links + ships: the territory
#define OFF_GS_TER_VOLUME 0x2030
#define OFF_TER_VOLUME_GRID 0x40C
#define TER_TILE_ELEMENT 0x18

// Tiles per team in one of the GameState's tile maps; false if unreadable.
static bool CountTerritoryTiles(uint8_t *gs, int mapOff, int *t1, int *t2, int *mapTiles) {
  *t1 = *t2 = *mapTiles = 0;
  uint8_t *map = gs + mapOff;
  uint8_t *data = *(uint8_t **)map;
  int num = *(int32_t *)(map + 0x08);
  int numFree = *(int32_t *)(map + 0x34);
  if (num <= 0)
    return true;
  if (!data || num > 4 * 1024 * 1024 || !IsReadable(data, (size_t)num * TER_TILE_ELEMENT))
    return false;
  uint32_t *bits = *(uint32_t **)(map + 0x20) ? *(uint32_t **)(map + 0x20) : (uint32_t *)(map + 0x10);
  if (numFree > 0 && !IsReadable(bits, ((size_t)num + 31) / 32 * 4))
    return false;
  for (int i = 0; i < num; ++i) {
    if (numFree > 0 && !(bits[i >> 5] & (1u << (i & 31))))
      continue;
    float a = *(float *)(data + (size_t)i * TER_TILE_ELEMENT + 4);
    float b = *(float *)(data + (size_t)i * TER_TILE_ELEMENT + 8);
    ++*mapTiles;
    if (a + b > 0.0f) {
      if (a <= b) ++*t2;
      else ++*t1;
    }
  }
  return true;
}

struct ConquestMatch {
  void *gm;
  DWORD lastScore, lastLog, lastPointScan, armedAt;
  bool ended, pointsReady;
  int contributionTicks, contributionCalls, captureCalls;
  uint8_t *cps[16]; // the capture points SetUpCapturePoints found
  int numCps, ownerSyncs;
  float bestPotential; // highest TerritoryContribution ratio seen (diagnostic)
  int defenceLookups;  // kills whose team's points were looked up (POINT DEFENDED)
};
static ConquestMatch g_ter = {};

// The capture points (verified 2026-10-08 in the exe and MP_Gorge_Territory;
// not yet verified live). Operator test 10:24: "no capture indicator, and I
// couldn't capture them", and the score rule above logged "0 in the map" all
// match. Each _Territory sublevel places CapturePoint_TER_BP actors -- A and B
// (capturable, m_timeToOwn 20) and the two team bases (m_bIsLocked,
// m_initialOwningTeam) -- and NOTHING in this exe sets them up:
//   - YCapturePoint_TER (UClass* at 0x3E11FA0, size 0x500; ctor 0x52CF40)
//     starts with m_isActive (+0x4B0) false, m_ownedByTeam (+0x450) none and
//     m_stationIndex (+0x3E4) unset.
//   - Its tick (0x55F030, vtable slot 122) runs the capture logic (0x5583F0)
//     only when m_isActive is set (and +0x400, which the TER ctor sets, and the
//     match runs). Activate (exec 0x73CC40 -> 0x533420) sets it.
//   - The GameState's capture-point setup 0x39F750 -- the one that fills the
//     influence sources (gs+0x1FE8, one 0x40-byte entry per m_stationIndex:
//     owner team, location, radius +0x4FC, linkable points) and builds the
//     tile map (0x3ACB60) -- skips points whose index is below 0 ("Tried
//     initializing a capture point with an invalid index") and has no caller
//     in this exe at all. Captures call the GameState back (owner change ->
//     vtable +0x838 = 0x3A2610 -> rebuild) once it has run.
//   - SetCapturePoint (exec 0x7761C0 -> 0x558CD0, arg EYTeam) sets the owner.
// So once a second until it has happened, this gives every capture point an
// index (by name -- GUESS: the original order is not known; only uniqueness
// matters to the code above), the team bases their m_initialOwningTeam, calls
// Activate on each, then runs 0x39F750.
#define OFF_CLASSPTR_CAPTURE_POINT_TER 0x3E11FA0
#define OFF_CP_STATION_INDEX 0x3E4
#define OFF_CP_LOCKED 0x401
#define OFF_CP_INITIAL_OWNER 0x402
#define OFF_CP_OWNER 0x450
#define OFF_CP_ACTIVE 0x4B0
#define RVA_CP_SET_OWNER 0x558CD0
#define RVA_CP_ACTIVATE 0x533420
#define RVA_GS_TER_SETUP_CAPTURE_POINTS 0x39F750
// The GameState's own ship pass (0x394A30, from its tick 0x3AAB90) leaves each
// ship's claimed tile count at pawn +0x858 -- tiles where neither the
// capture-point map already gives them to the ship's team nor a stronger
// influence wins, and not tiles an ally already claimed -- over the ships it
// gathered at gs+0x1E88 (TArray<TWeakObjectPtr<APawn>>, count +0x1E90).
#define OFF_GS_TER_SHIPS 0x1E88
#define OFF_PAWN_TER_TILES 0x858
typedef void(__fastcall *tCpSetOwner)(void *cp, uint8_t team);
typedef void(__fastcall *tCpActivate)(void *cp);
typedef void(__fastcall *tGsSetupCapturePoints)(void *gs);

static bool SetUpCapturePoints(uint8_t *gs) {
  void *cpCls = *(void **)(g_base + OFF_CLASSPTR_CAPTURE_POINT_TER);
  FUObjectArrayMin *arr = GObjects();
  if (!cpCls || !arr || !arr->Objects)
    return false;
  uint8_t *cps[16];
  const char *names[16];
  int n = 0;
  for (int i = 0; i < arr->NumElements && n < 16; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD))
      continue;
    UObjectMin *c = o->Class;
    bool is = false;
    for (int d = 0; c && d < 3; ++d, c = *(UObjectMin **)((uint8_t *)c + OFF_USTRUCT_SUPER))
      if (c == cpCls) { is = true; break; }
    if (!is)
      continue;
    names[n] = NameText(o->Name);
    cps[n++] = (uint8_t *)o;
  }
  if (n == 0)
    return false;
  for (int a = 1; a < n; ++a) // by name: A, B, ..., Team1Base, Team2Base
    for (int b = a; b > 0 && names[b - 1] && names[b] && strcmp(names[b - 1], names[b]) > 0; --b) {
      uint8_t *t = cps[b]; cps[b] = cps[b - 1]; cps[b - 1] = t;
      const char *tn = names[b]; names[b] = names[b - 1]; names[b - 1] = tn;
    }
  for (int i = 0; i < n; ++i) {
    uint8_t *cp = cps[i];
    if (*(int32_t *)(cp + OFF_CP_STATION_INDEX) < 0 || *(int32_t *)(cp + OFF_CP_STATION_INDEX) >= n)
      *(int32_t *)(cp + OFF_CP_STATION_INDEX) = i;
    uint8_t initial = cp[OFF_CP_INITIAL_OWNER];
    if ((initial == 1 || initial == 2) && cp[OFF_CP_OWNER] != initial)
      ((tCpSetOwner)(g_base + RVA_CP_SET_OWNER))(cp, initial);
    if (!cp[OFF_CP_ACTIVE])
      ((tCpActivate)(g_base + RVA_CP_ACTIVATE))(cp);
    Logf("conquest: capture point %s -- index %d, owner %d (initial %d), locked %d, active %d", names[i] ? names[i] : "?",
         *(int32_t *)(cp + OFF_CP_STATION_INDEX), cp[OFF_CP_OWNER], initial, cp[OFF_CP_LOCKED], cp[OFF_CP_ACTIVE]);
  }
  ((tGsSetupCapturePoints)(g_base + RVA_GS_TER_SETUP_CAPTURE_POINTS))(gs);
  Logf("conquest: %d capture points set up; influence sources %d, tile map %d tiles", n,
       *(int32_t *)(gs + 0x1FF0), *(int32_t *)(gs + OFF_GS_TER_TILE_MAP + 8));
  for (int i = 0; i < n; ++i)
    g_ter.cps[i] = cps[i];
  g_ter.numCps = n;
  return true;
}

// A captured point's territory
//
// Player reports 2026-10-29: the two capturable points "that should claim a
// lot of map for your team still cannot be captured". They do flip (6 and 9
// captures in the 07:33 and 00:04 Skybridge matches), but the point map never
// changed: "points 33/33 of 66" from the first update to the last, in all 273
// updates of both matches -- the two bases' tiles, and nothing for A or B,
// whoever held them. Verified in the exe 2026-10-29:
//   - Each influence source (gs+0x1FE8, 0x40-byte entries, count gs+0x1FF0)
//     carries its OWN copy of the point's team at +0x00, written once by the
//     setup 0x39F750 (A and B are neutral then, so they claim nothing). The
//     tile map 0x3ACB60 reads only that copy.
//   - The one function that updates it is GameState_TER vtable +0x838 =
//     0x3A2610 (gs, EYTeam, station index, FString* letter, TArray<AController*>*
//     capturers): it writes the team, rebuilds the map (0x3ACB60), and plays
//     the voice lines -- "#Gamemode_TER_SecuredCP" for the capturers (matched
//     by pawn +0x3F8), "#Gamemode_TER_Team/EnemySecuredCPAlpha/Beta/Charly"
//     (0x3843B0, by the letter A/B/C) for every other ship. Nothing in this
//     exe calls it (no direct caller; no vtable call reaches it): the server
//     build's capture handler did.
//   - A capture's own path (OnCaptured 0x55E0D0 -> the point's vtable +0x5F0
//     = 0x536510) rebuilds the map from the stale copy, and tells the GameState
//     only through the FIRST LOCAL player controller's CapturePointOwnerChanged
//     (vtable +0x1008, an empty `ret` in YPlayerController) -- the client's
//     minimap path, not the server's.
// CORRECTED 2026-11-04: 0x3A2610 is the body of a UFunction,
// YGameState_TER::OnCapturePointHasBeenCaptured (exec 0x7629E0, registered
// with flags 0x24CC0 = Net | NetReliable | Native | Event | NetMulticast |
// Public; params team byte +0, cpIdx int +4, capturePointName FString +8,
// objectiveCompletedController TArray<AController*> +0x18, reflection
// 0x8E5C90). So the server build MULTICAST it, and every client rebuilt its
// own copy: calling the body on the host left the players' minimaps without
// A/B territory (player report 2026-11-04, Gorge: "capturing A and B does not
// give visibly marked team-color territory", while the host counted it). The
// mod now sends the RPC through ProcessEvent and calls the body itself only if
// the host's own copy did not change (a dedicated net mode multicasts without
// running it locally).
//
// So after a capture this calls 0x3A2610 with the point's owner (+0x450),
// station index (+0x3E4), m_UILetter (+0x3D0, FString) and the capturing
// team's ships' controllers in range; and once a second any point whose copy
// still disagrees (a neutralisation, or a path this does not hook) is synced
// with no capturers. The links (+0x1F98, m_linkableCPs, built in the
// GameState tick from the same entries) follow the copy too.
#define OFF_GS_TER_SOURCES 0x1FE8 // TArray of 0x40-byte influence sources, count +0x1FF0
#define TER_SOURCE_SIZE 0x40
#define VT_GS_TER_CP_OWNER_CHANGED 0x838
#define RVA_GS_TER_CP_OWNER_CHANGED 0x3A2610
#define OFF_CP_UI_LETTER 0x3D0
struct TArrayPtrMin {
  void **data;
  int32_t num, max;
};
typedef void(__fastcall *tGsCpOwnerChanged)(void *gs, uint32_t team, int32_t index, void *letter,
                                            TArrayPtrMin *capturers);
// ProcessEvent and FindFunctionChecked, as defined with the end-of-match
// stats below (same values).
#define RVA_FIND_FUNCTION_CHECKED_CP 0xD57C90
#define VT_PROCESS_EVENT_CP 0x1A8
typedef void *(__fastcall *tFindFunctionCheckedCp)(void *obj, uint64_t name);
typedef void(__fastcall *tProcessEventVirtCp)(void *obj, void *fn, void *parms);

// Sync one point's influence-source team with its owner. Returns true when it
// called the GameState (the copy disagreed).
static bool SyncPointOwner(uint8_t *gs, uint8_t *cp, void **capturers, int numCapturers, const char *why) {
  if (!gs || !cp || !IsReadable(gs + OFF_GS_TER_SOURCES, 16) || !IsReadable(cp + OFF_CP_OWNER, 1) ||
      !IsReadable(cp + OFF_CP_STATION_INDEX, 4) || !IsReadable(cp + OFF_CP_UI_LETTER, 16))
    return false;
  // Only a YGameState_TER has 0x3A2610 in that slot.
  void **vt = *(void ***)gs;
  if (!IsReadable(vt + VT_GS_TER_CP_OWNER_CHANGED / 8, 8) ||
      vt[VT_GS_TER_CP_OWNER_CHANGED / 8] != (void *)(g_base + RVA_GS_TER_CP_OWNER_CHANGED))
    return false;
  uint8_t *src = *(uint8_t **)(gs + OFF_GS_TER_SOURCES);
  int count = *(int32_t *)(gs + OFF_GS_TER_SOURCES + 8);
  int idx = *(int32_t *)(cp + OFF_CP_STATION_INDEX);
  if (!src || idx < 0 || idx >= count || !IsReadable(src + (size_t)idx * TER_SOURCE_SIZE, 4))
    return false;
  uint32_t had = *(uint32_t *)(src + (size_t)idx * TER_SOURCE_SIZE);
  uint32_t owner = cp[OFF_CP_OWNER];
  if (had == owner)
    return false;
  int before1 = 0, before2 = 0, tiles = 0;
  CountTerritoryTiles(gs, OFF_GS_TER_TILE_MAP, &before1, &before2, &tiles);
  TArrayPtrMin arr = {capturers, numCapturers, numCapturers};
  // The multicast, for the clients (and the host where it runs locally).
  // Shallow copies of the letter and the capturer list: ProcessEvent does
  // not destroy the caller's parameter block.
  bool sent = false;
  {
    static void *s_fn = nullptr;
    if (!s_fn) {
      FNameMin n = {};
      ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, L"OnCapturePointHasBeenCaptured", 1 /* FNAME_Add */);
      s_fn = ((tFindFunctionCheckedCp)(g_base + RVA_FIND_FUNCTION_CHECKED_CP))(gs, *(uint64_t *)&n);
    }
    if (s_fn) {
      alignas(16) uint8_t parms[0x28] = {};
      parms[0] = (uint8_t)owner;
      *(int32_t *)(parms + 4) = idx;
      memcpy(parms + 8, cp + OFF_CP_UI_LETTER, 16);
      memcpy(parms + 0x18, &arr, 16);
      __try {
        ((tProcessEventVirtCp)vt[VT_PROCESS_EVENT_CP / 8])(gs, s_fn, parms);
        sent = true;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("conquest: EXCEPTION sending OnCapturePointHasBeenCaptured");
      }
    }
  }
  bool ranHere = *(uint32_t *)(src + (size_t)idx * TER_SOURCE_SIZE) == owner;
  if (!ranHere)
    ((tGsCpOwnerChanged)vt[VT_GS_TER_CP_OWNER_CHANGED / 8])(gs, owner, idx, cp + OFF_CP_UI_LETTER, &arr);
  int after1 = 0, after2 = 0;
  CountTerritoryTiles(gs, OFF_GS_TER_TILE_MAP, &after1, &after2, &tiles);
  ++g_ter.ownerSyncs;
  const char *nm = NameText(((UObjectMin *)cp)->Name);
  Logf("conquest: %s (index %d) owner %u -> %u (%s, %d capturer(s)) -- %s; point map T1 %d -> "
       "%d, T2 %d -> %d tiles", nm ? nm : "?", idx, had, owner, why, numCapturers,
       !sent ? "multicast NOT sent, GameState told directly (0x3A2610)"
             : ranHere ? "multicast OnCapturePointHasBeenCaptured sent (ran here too)"
                       : "multicast OnCapturePointHasBeenCaptured sent, host told directly (0x3A2610)",
       before1, after1, before2, after2);
  return true;
}

// Tiles each team's ships claimed (the GameState's own per-ship counts).
static void CountShipTiles(uint8_t *gs, int *t1, int *t2, int *ships) {
  *t1 = *t2 = *ships = 0;
  uint8_t *data = *(uint8_t **)(gs + OFF_GS_TER_SHIPS);
  int num = *(int32_t *)(gs + OFF_GS_TER_SHIPS + 8);
  if (!data || num <= 0 || num > 256 || !IsReadable(data, (size_t)num * 8))
    return;
  for (int i = 0; i < num; ++i) {
    uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * 8);
    if (!pawn || !IsReadable(pawn + OFF_PAWN_TER_TILES, 4))
      continue;
    int tiles = *(int32_t *)(pawn + OFF_PAWN_TER_TILES);
    int team = ShipTeam(pawn);
    if (tiles <= 0 || !team)
      continue;
    ++*ships;
    (team == 1 ? *t1 : *t2) += tiles;
  }
}

// ---------------------------------------------------------------------------
// Capture and ship-speed diagnostics (on; dn_host_no_conquest_capture_log.txt
// turns them off)
//
// Player report 2026-10-29 (Skybridge, solo with bots): flying into A or B
// captured nothing. The same evening on Gorge two players captured A and B
// (host log: capturers VH_YPlayerCtrl_TER_BP_C), so captures do work for
// players. Which condition stopped them is not known. The capture logic
// (0x5583F0, from the point's tick), read in the exe:
//   - Candidates are the actors overlapping the point's sphere; 0x536A00 keeps
//     a ship only if its CENTRE is within m_overlapRadius (+0x404) and its
//     state (+0x941) is not 2 or 3, and adds the ship's influence (+0x438) to
//     its team's slot of the point's per-team array (+0x440, 5 floats).
//   - More than one team with influence = contested (+0x4A1): no progress.
//   - Progress (+0x4A4) grows by (influence * m_captureSpeedUpTimePerSecond
//     +0x49C + m_captureReductionTimePerSecond +0x460) per second, after first
//     draining another team's progress, until m_timeToOwn (+0x4A8; when owned
//     and +0x4C4 is set, m_timeToNeutralize +0x4AC).
// So every 2 s, while a human ship is within 1.5x the radius of an unlocked
// point, this logs that point's state and every ship near it; and every 30 s
// each ship's speed, measured from its position (bots reported slower than
// players' heaviest Dreadnoughts).
#define OFF_CP_RADIUS 0x404
#define OFF_CP_INFLUENCE 0x440
#define OFF_CP_CAPTURING_TEAM 0x458
#define OFF_CP_PREV_CAPTURING_TEAM 0x459
#define OFF_CP_SPEED_UP 0x49C
#define OFF_CP_REDUCTION 0x460
#define OFF_CP_OBJECTIVE_TEAMS 0x478
#define OFF_CP_BEING_CAPTURED 0x4A0
#define OFF_CP_CONTESTED 0x4A1
#define OFF_CP_PROGRESS 0x4A4
#define OFF_CP_TIME_TO_OWN 0x4A8
#define OFF_CP_TIME_TO_NEUTRALIZE 0x4AC
#define OFF_PAWN_CAPTURE_INFLUENCE 0x438
#define OFF_PAWN_SHIP_STATE 0x941
#define OFF_CP_PAWNS_IN_RANGE 0x420

static bool ConquestCaptureLogEnabled() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_CONQUEST_CAPTURE_LOG", "dn_host_no_conquest_capture_log.txt") ? 0 : 1;
  return s_on == 1;
}

static bool ActorLocation(void *actor, float out[3]) {
  if (!IsReadable((uint8_t *)actor + OFF_ACTOR_ROOT_COMPONENT, 8))
    return false;
  uint8_t *comp = *(uint8_t **)((uint8_t *)actor + OFF_ACTOR_ROOT_COMPONENT);
  if (!comp || !IsReadable(comp + OFF_COMP_WORLD_LOC, 12))
    return false;
  memcpy(out, comp + OFF_COMP_WORLD_LOC, 12);
  return true;
}

static bool IsHumanShip(uint8_t *pawn) {
  if (!IsReadable(pawn + OFF_PAWN_CONTROLLER, 8))
    return false;
  void *ctrl = *(void **)(pawn + OFF_PAWN_CONTROLLER);
  return ctrl && strstr(ClassNameOf(ctrl), "PlayerCtrl") != nullptr;
}

// The point's tuning, once per point at set-up.
static void LogCapturePointTuning(uint8_t *cp, const char *name) {
  if (!IsReadable(cp + OFF_CP_OBJECTIVE_TEAMS, 16) || !IsReadable(cp + OFF_CP_TIME_TO_NEUTRALIZE, 4))
    return;
  uint8_t *teams = *(uint8_t **)(cp + OFF_CP_OBJECTIVE_TEAMS);
  int numTeams = *(int32_t *)(cp + OFF_CP_OBJECTIVE_TEAMS + 8);
  char list[32] = "";
  for (int i = 0, o = 0; teams && i < numTeams && i < 8 && IsReadable(teams + i, 1); ++i)
    o += _snprintf_s(list + o, sizeof(list) - o, _TRUNCATE, "%s%d", i ? "," : "", teams[i]);
  Logf("conquest capture: %s -- radius %.0f, time to own %.1f s, to neutralize %.1f s, speed-up %.2f/s per "
       "influence, reduction %.2f/s, objective teams [%s]",
       name, *(float *)(cp + OFF_CP_RADIUS), *(float *)(cp + OFF_CP_TIME_TO_OWN),
       *(float *)(cp + OFF_CP_TIME_TO_NEUTRALIZE), *(float *)(cp + OFF_CP_SPEED_UP),
       *(float *)(cp + OFF_CP_REDUCTION), list);
}

static void CaptureWatch(uint8_t *gs, uint8_t **cps, int numCps) {
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (now - s_last < 2000)
    return;
  s_last = now;
  uint8_t *data = *(uint8_t **)(gs + OFF_GS_TER_SHIPS);
  int num = *(int32_t *)(gs + OFF_GS_TER_SHIPS + 8);
  if (!data || num <= 0 || num > 256 || !IsReadable(data, (size_t)num * 8))
    return;
  for (int c = 0; c < numCps; ++c) {
    uint8_t *cp = cps[c];
    if (!cp || cp[OFF_CP_LOCKED] || !IsReadable(cp + OFF_CP_PROGRESS, 0x10) ||
        !IsReadable(cp + OFF_CP_PAWNS_IN_RANGE, 0x30))
      continue;
    float at[3];
    float radius = *(float *)(cp + OFF_CP_RADIUS);
    if (!ActorLocation(cp, at) || !(radius > 0.0f))
      continue;
    char ships[640] = "";
    int o = 0, numNear = 0;
    bool human = false;
    void **inRange = *(void ***)(cp + OFF_CP_PAWNS_IN_RANGE);
    int numInRange = *(int32_t *)(cp + OFF_CP_PAWNS_IN_RANGE + 8);
    for (int i = 0; i < num; ++i) {
      uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * 8);
      float p[3];
      if (!pawn || !IsReadable(pawn + OFF_PAWN_SHIP_STATE, 1) || !ActorLocation(pawn, p))
        continue;
      float dx = p[0] - at[0], dy = p[1] - at[1], dz = p[2] - at[2];
      float ratio = sqrtf(dx * dx + dy * dy + dz * dz) / radius;
      if (ratio > 1.5f)
        continue;
      bool isHuman = IsHumanShip(pawn);
      human |= isHuman;
      bool listed = false;
      for (int k = 0; inRange && k < numInRange && k < 64 && IsReadable(inRange + k, 8); ++k)
        listed |= inRange[k] == pawn;
      ++numNear;
      if (o < (int)sizeof(ships) - 96)
        o += _snprintf_s(ships + o, sizeof(ships) - o, _TRUNCATE, "%s%.28s T%d%s %.2fr infl %.2f state %d%s",
                         o ? "; " : "", ClassNameOf(pawn), ShipTeam(pawn), isHuman ? " HUMAN" : "", ratio,
                         *(float *)(pawn + OFF_PAWN_CAPTURE_INFLUENCE), pawn[OFF_PAWN_SHIP_STATE],
                         listed ? " counted" : "");
    }
    if (!human)
      continue;
    float *infl = *(float **)(cp + OFF_CP_INFLUENCE);
    int numInfl = *(int32_t *)(cp + OFF_CP_INFLUENCE + 8);
    float f[5] = {0, 0, 0, 0, 0};
    for (int t = 0; infl && t < numInfl && t < 5 && IsReadable(infl + t, 4); ++t)
      f[t] = infl[t];
    Logf("conquest capture: %s owner %d capturing %d (prev %d) %s%s progress %.1f/%.1f, influence T1 %.2f T2 %.2f, "
         "%d counted -- near: %s",
         NameText(((UObjectMin *)cp)->Name), cp[OFF_CP_OWNER], cp[OFF_CP_CAPTURING_TEAM],
         cp[OFF_CP_PREV_CAPTURING_TEAM], cp[OFF_CP_BEING_CAPTURED] ? "being captured" : "idle",
         cp[OFF_CP_CONTESTED] ? " CONTESTED" : "", *(float *)(cp + OFF_CP_PROGRESS),
         *(float *)(cp + OFF_CP_TIME_TO_OWN), f[1], f[2], numInRange, numNear ? ships : "-");
  }
}

static void ShipSpeedLog(uint8_t *gs) {
  struct Sample { void *pawn; float at[3]; DWORD t; };
  static Sample s_prev[64];
  static int s_numPrev = 0;
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (s_last && now - s_last < 30000)
    return;
  s_last = now;
  uint8_t *data = *(uint8_t **)(gs + OFF_GS_TER_SHIPS);
  int num = *(int32_t *)(gs + OFF_GS_TER_SHIPS + 8);
  if (!data || num <= 0 || num > 64 || !IsReadable(data, (size_t)num * 8))
    return;
  Sample cur[64];
  int numCur = 0;
  for (int i = 0; i < num; ++i) {
    uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * 8);
    Sample s = {pawn, {0, 0, 0}, now};
    if (!pawn || !ActorLocation(pawn, s.at))
      continue;
    cur[numCur++] = s;
    for (int k = 0; k < s_numPrev; ++k) {
      if (s_prev[k].pawn != pawn)
        continue;
      float dx = s.at[0] - s_prev[k].at[0], dy = s.at[1] - s_prev[k].at[1], dz = s.at[2] - s_prev[k].at[2];
      float secs = (now - s_prev[k].t) / 1000.0f;
      if (secs > 1.0f)
        Logf("conquest speed: %s T%d%s -- %.0f units/s average over %.0f s", ClassNameOf(pawn), ShipTeam(pawn),
             IsHumanShip(pawn) ? " HUMAN" : "", sqrtf(dx * dx + dy * dy + dz * dz) / secs, secs);
      break;
    }
  }
  memcpy(s_prev, cur, sizeof(Sample) * numCur);
  s_numPrev = numCur;
}

// ---------------------------------------------------------------------------
// Conquest personal score
//
// The scoring table has four Conquest rows -- TerritoryContribution
// ("TERRITORY HELD"), TerritoryCleared ("HARVESTER"), TerritoryCapturedPoint
// ("POINT SECURED"), TerritoryProtectCP ("POINT DEFENDED") -- and no Conquest
// host ever scored one. Verified in the exe 2026-10-28:
//   - They belong to UYScoringEventManager_Territory (class 0x614A90, parent
//     YScoringEventManager_MP, size 0x7C0). Its init (vtable +0x1E0 =
//     0x422980) runs the MP init (0x3FD6C0: the kill/assist/... handlers),
//     then binds CheckTerritoryCleared (0x416A30) and CheckProtectCP
//     (0x416430) to the manager's kill delegate (+0xA0, the one every kill
//     broadcasts), CheckTerritoryConquered (0x416D30) to +0x670, a no-op to
//     +0x6E0 (TerritoryCapturingPoint, no score) and
//     CheckTerritoryCapturedPoint (0x4168C0) to +0x750.
//   - NOTHING in the exe creates that class. Every multiplayer game mode makes
//     its manager in 0x369AF0 / 0x369A20 (two identical copies in different
//     game mode vtables): NewObject<YScoringEventManager_MP>(gm,
//     "ScoringEventManager") into gm+0x740, then vtable +0x1E0(mgr, world,
//     gm). YGameMode_Territory overrides nothing but its destructor, so the
//     server build's override that made the Territory manager is gone, and
//     Conquest has been running the plain MP manager.
//   - And nothing broadcasts +0x670 or +0x750: that was server game mode
//     code too.
// So: for a YGameMode_Territory, the creator makes the Territory manager
// instead (same outer, name, flags and init). Kills then reach the two kill
// checks on their own. Every score update (10 s) this calls
// CheckTerritoryConquered for each ship the GameState counts (gs+0x1E88), and
// after a capture (0x55E0D0, below) CheckTerritoryCapturedPoint for each
// player of the new owner's ships in the point's radius -- the list the
// exe's own capture code builds for its owner-change delegate (0x542990:
// m_pawnsWithinRange +0x420 of that team -> APawn::Controller).
// The checks themselves are the game's: CheckTerritoryConquered scores when
// the ship holds more of its potential territory than the row's first value
// (0.6; GetPawnTerritoryPotentialClaimedPercentage 0x41FC80 = pawn +0x854,
// cut by the second value 0.75 for every ally whose radius it is in, over its
// own radius' share of the grid).
// GUESS: the conquered check runs at each score update (the original's
// interval is unknown; the ribbon wants 20 of them), and every capture scores
// for the capturers, neutral or enemy point alike (the check does not ask).
#define RVA_GM_CREATE_SCORING_MGR_A 0x369AF0
#define RVA_GM_CREATE_SCORING_MGR_B 0x369A20
#define RVA_SCORING_MGR_TERRITORY_CLASS 0x614A90 // StaticClass(L"/Script/DreadGame")
#define RVA_STATIC_CONSTRUCT_OBJECT 0xD759E0     // as 0x369AF0 calls it
#define RVA_FNAME_FROM_WIDE 0xC9CFA0             // FName(const TCHAR*, FNAME_Add)
#define RVA_TER_CHECK_CONQUERED 0x416D30
#define RVA_TER_CHECK_CAPTURED_POINT 0x4168C0
#define RVA_CP_ON_CAPTURED 0x55E0D0              // (cp, bool silent)
#define RVA_PAWN_GET_HEALTH 0x579170             // leaf: health component +0x9A8 -> +0x1D8
#define OFF_GM_SCORING_MGR 0x740
#define VT_SCORING_MGR_INIT 0x1E0
#define OFF_CP_PAWNS_IN_RANGE 0x420              // TArray<APawn*> m_pawnsWithinRange
#define TER_SCORING_EVENT_SIZE 0x40              // the checks read +0x08 (the player state)
// GetPawnTerritoryPotentialClaimedPercentage (mgr, pawn, crowding factor):
// pawn +0x854 (its claimed tiles / the grid, set by the GameState's ship pass
// at 0x394E84) over pi r^2 / grid area, r from gs+0x2020 by ship class.
#define RVA_TER_POTENTIAL_CLAIMED 0x41FC80
typedef float(__fastcall *tTerPotentialClaimed)(void *mgr, void *pawn, float crowding);
typedef void(__fastcall *tGmCreateScoringMgr)(void *gm);
typedef void *(__fastcall *tStaticClassFn)(const wchar_t *package);
typedef void *(__fastcall *tStaticConstructObject)(void *cls, void *outer, uint64_t name, uint32_t flags,
                                                   uint32_t internalFlags, void *tmpl, bool copyTransients,
                                                   void *instancingGraph);
typedef uint64_t *(__fastcall *tFNameFromWide)(uint64_t *out, const wchar_t *s, int find);
typedef void(__fastcall *tTerCheck)(void *mgr, void *event);
typedef float(__fastcall *tPawnGetHealth)(void *pawn);
typedef void(__fastcall *tCpOnCaptured)(void *cp, char silent);
static tGmCreateScoringMgr g_origCreateScoringMgrA = nullptr;
static tGmCreateScoringMgr g_origCreateScoringMgrB = nullptr;
static tCpOnCaptured g_origCpOnCaptured = nullptr;

static void *TerritoryScoringClass() {
  static void *s_cls = nullptr;
  if (!s_cls)
    s_cls = ((tStaticClassFn)(g_base + RVA_SCORING_MGR_TERRITORY_CLASS))(L"/Script/DreadGame");
  return s_cls;
}

// The Territory manager of this game mode, or null.
static void *TerritoryScoringManager(uint8_t *gm) {
  if (!gm || !IsReadable(gm + OFF_GM_SCORING_MGR, 8))
    return nullptr;
  UObjectMin *mgr = *(UObjectMin **)(gm + OFF_GM_SCORING_MGR);
  void *cls = TerritoryScoringClass();
  return mgr && cls && IsReadable(mgr, sizeof(UObjectMin)) && mgr->Class == cls ? mgr : nullptr;
}

// Onslaught has the same hole (2026-12-22). Its own manager is
// UYScoringEventManager_Invasion (class 0x614950, vtable 0x2F10AA8, size 0x670,
// ctor 0x40DEF0 = the shared base ctor + that vtable). Its init (+0x1E0 =
// 0x422930) runs the MP init and then replaces the one handler of the AI ship
// kill list (+0x180): the MP manager answers every creep kill with Suppression
// (0x3F1D30), the Invasion one (0x415AF0, "Invasion ScoringEvent - Kill AI!!!")
// picks AITargetL/M/H by the victim's class against the game mode's own creep
// classes, pays the assists (AITarget*Assist, by damage share), and falls back
// to Suppression for any other AI. The route to it is native: Killed 0x375850
// -> manager +0x208 (0x427120) -> +0x180 for a victim whose vtable +0x7E0 is
// true (fighters; the assault and command ships through HookTdmKilled's flag).
// Nothing in the exe creates that class, and the six rows were awarded 0 times
// in 464 results.
#define RVA_SCORING_MGR_INVASION_CLASS 0x614950
static bool CreateTerritoryScoringManager(uint8_t *gm) {
  bool invasion = ClassChainContains((UObjectMin *)gm, "YGameMode_Invasion");
  if (!invasion && !ClassChainContains((UObjectMin *)gm, "YGameMode_Territory"))
    return false;
  const char *mode = invasion ? "onslaught" : "conquest", *kind = invasion ? "Invasion" : "Territory";
  void *cls = invasion ? ((tStaticClassFn)(g_base + RVA_SCORING_MGR_INVASION_CLASS))(L"/Script/DreadGame")
                       : TerritoryScoringClass();
  if (!cls) {
    Logf("%s scoring: YScoringEventManager_%s class not found -- the MP manager stays", mode, kind);
    return false;
  }
  uint64_t name = 0;
  ((tFNameFromWide)(g_base + RVA_FNAME_FROM_WIDE))(&name, L"ScoringEventManager", 1);
  void *mgr = ((tStaticConstructObject)(g_base + RVA_STATIC_CONSTRUCT_OBJECT))(cls, gm, name, 0, 0, nullptr, false, nullptr);
  *(void **)(gm + OFF_GM_SCORING_MGR) = mgr;
  if (mgr) {
    void *world = ((tGetWorld)(*(void ***)gm)[VT_ACTOR_GET_WORLD / 8])(gm);
    ((void(__fastcall *)(void *, void *, void *))(*(void ***)mgr)[VT_SCORING_MGR_INIT / 8])(mgr, world, gm);
  }
  Logf("%s scoring: game mode %p -- scoring manager %p %s (the server build's %s manager; "
       "enabled %d)", mode, gm, mgr, ClassNameOf(mgr), kind, mgr ? ((uint8_t *)mgr)[0x5E0] : -1);
  return true;
}

static void __fastcall HookCreateScoringMgrA(void *gm) {
  bool done = false;
  __try {
    done = CreateTerritoryScoringManager((uint8_t *)gm);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("scoring manager: EXCEPTION 0x%08X creating the mode's own manager", GetExceptionCode());
  }
  if (!done)
    g_origCreateScoringMgrA(gm);
}

static void __fastcall HookCreateScoringMgrB(void *gm) {
  bool done = false;
  __try {
    done = CreateTerritoryScoringManager((uint8_t *)gm);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("scoring manager: EXCEPTION 0x%08X creating the mode's own manager", GetExceptionCode());
  }
  if (!done)
    g_origCreateScoringMgrB(gm);
}

// One Territory check for one player (the event's +0x08 weak pointer). False
// when the controller has no player state to score for (bots).
//
// The event names a PLAYER STATE, not a controller: the award function both
// checks end in (0x41CF90) acts only on a YPlayerReplicationInfo or a
// YNPCReplicationInfo and silently ignores anything else. Until 2026-12-22 the
// controller was passed, so POINT SECURED and TERRITORY HELD never fired (0
// awards in 581 captures with a capturer in range, 12-14..12-22). The game's
// own kill events carry the player state, which is why HARVESTER worked. The
// checks' other use of it, vtable +0x5C0 (its ship), forwards to the
// controller's (YPlayerReplicationInfo 0x5B9E40).
static bool TerCheckFor(void *mgr, uintptr_t rva, void *controller) {
  uint8_t *c = (uint8_t *)controller;
  if (!IsReadable(c + OFF_PC_PLAYER_STATE, 8))
    return false;
  uint8_t *pri = *(uint8_t **)(c + OFF_PC_PLAYER_STATE);
  // Its owner (+0xC8) is what 0x5B9E40 forwards to; it must be this controller.
  if (!IsReadable(pri, 0x941) || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo") ||
      *(void **)(pri + 0xC8) != controller)
    return false;
  alignas(16) uint8_t ev[TER_SCORING_EVENT_SIZE] = {};
  ((tWeakSet)(g_base + RVA_WEAK_PTR_SET))(ev + 8, pri);
  ((tTerCheck)(g_base + rva))(mgr, ev);
  return true;
}

// The points a team owns, for POINT DEFENDED (2026-12-22)
//
// The game's own check for it, CheckProtectCP (0x416430, bound to the kill
// delegate), asks the game mode for the killer team's capture points at
// 0x4166DC -> 0x158B930 (gm, TArray<AYCapturePoint*>* out, uint8 team). In
// this exe that function is an empty stub (returns no points; the server
// build's body is gone), so POINT DEFENDED never fired. It is shared by three
// unrelated callers, so only the call from CheckProtectCP is answered, told
// apart by its return address. The game does the rest: it skips locked points
// (the home bases), measures the distance to the victim against the table's
// 13000 and frees the list (0xBFC9C0).
#define RVA_EMPTY_LIST_STUB 0x158B930
#define RVA_PROTECT_CP_LIST_RETURN 0x4166E1
typedef void *(__fastcall *tTeamPoints)(void *gm, TArrayIntMin *out, uint32_t team);
static tTeamPoints g_origEmptyListStub = nullptr;

static void *__fastcall HookEmptyListStub(void *gm, TArrayIntMin *out, uint32_t team) {
  void *caller = __builtin_return_address(0);
  void *ret = g_origEmptyListStub(gm, out, team);
  if ((uintptr_t)caller != g_base + RVA_PROTECT_CP_LIST_RETURN)
    return ret;
  __try {
    uint8_t t = (uint8_t)team;
    if (!gm || gm != g_ter.gm || !g_ter.pointsReady || (t != 1 && t != 2))
      return ret;
    uint8_t *own[16];
    int n = 0;
    for (int i = 0; i < g_ter.numCps && n < 16; ++i)
      if (IsReadable(g_ter.cps[i] + OFF_CP_OWNER, 1) && g_ter.cps[i][OFF_CP_OWNER] == t)
        own[n++] = g_ter.cps[i];
    if (!n)
      return ret;
    uint8_t **data = (uint8_t **)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))((size_t)n * 8, 0);
    if (!data)
      return ret;
    memcpy(data, own, (size_t)n * 8);
    out->data = (int32_t *)data;
    out->num = out->max = n;
    if (++g_ter.defenceLookups <= 3)
      Logf("conquest scoring: a kill by team %d -- %d point(s) of that team handed to the POINT DEFENDED check", t, n);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("conquest scoring: EXCEPTION 0x%08X listing a team's points", GetExceptionCode());
  }
  return ret;
}

// CheckTerritoryConquered for every live ship the GameState counts.
static int TerContributionPass(uint8_t *gm, uint8_t *gs) {
  void *mgr = TerritoryScoringManager(gm);
  if (!mgr)
    return 0;
  uint8_t *data = *(uint8_t **)(gs + OFF_GS_TER_SHIPS);
  int num = *(int32_t *)(gs + OFF_GS_TER_SHIPS + 8);
  if (!data || num <= 0 || num > 256 || !IsReadable(data, (size_t)num * 8))
    return 0;
  int calls = 0;
  for (int i = 0; i < num; ++i) {
    uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * 8);
    if (!pawn || !IsReadable(pawn + OFF_PAWN_CONTROLLER, 8) || !ShipTeam(pawn))
      continue;
    void *ctrl = *(void **)(pawn + OFF_PAWN_CONTROLLER);
    if (!ctrl || !(((tPawnGetHealth)(g_base + RVA_PAWN_GET_HEALTH))(pawn) > 0.0f))
      continue;
    if (TerCheckFor(mgr, RVA_TER_CHECK_CONQUERED, ctrl))
      ++calls;
    // Diagnostic for "TerritoryContribution never awards" (0 of 3,890 checks
    // in the two 10-29 Skybridge matches): the check scores when this ratio
    // (the ship's claimed share over its potential, allies within their
    // radius cutting it by the row's second value) beats the row's first,
    // VAL(0.6;0.75). The 0.75 here is that table value, for the log only.
    float ratio = ((tTerPotentialClaimed)(g_base + RVA_TER_POTENTIAL_CLAIMED))(mgr, pawn, 0.75f);
    if (ratio == ratio && ratio > g_ter.bestPotential)
      g_ter.bestPotential = ratio;
  }
  return calls;
}

// YCapturePoint::OnCaptured (0x55E0D0, silent = the setup path): after the
// game's own work, CheckTerritoryCapturedPoint for each capturer.
static void __fastcall HookCpOnCaptured(void *cp, char silent) {
  g_origCpOnCaptured(cp, silent);
  if (silent)
    return;
  __try {
    uint8_t *gm = (uint8_t *)g_ter.gm;
    uint8_t *p = (uint8_t *)cp;
    if (!gm || !IsReadable(p + OFF_CP_OWNER, 1) || !IsReadable(p + OFF_CP_PAWNS_IN_RANGE, 16))
      return;
    int team = p[OFF_CP_OWNER];
    uint8_t **pawns = *(uint8_t ***)(p + OFF_CP_PAWNS_IN_RANGE);
    int num = *(int32_t *)(p + OFF_CP_PAWNS_IN_RANGE + 8);
    // The capturing team's ships in range, by controller.
    void *ctrls[64];
    const char *kinds[64];
    int nCtrls = 0;
    if ((team == 1 || team == 2) && pawns && num > 0 && num <= 128 && IsReadable(pawns, (size_t)num * 8))
      for (int i = 0; i < num && nCtrls < 64; ++i) {
        uint8_t *pawn = pawns[i];
        if (!pawn || ShipTeam(pawn) != team || !IsReadable(pawn + OFF_PAWN_CONTROLLER, 8))
          continue;
        void *ctrl = *(void **)(pawn + OFF_PAWN_CONTROLLER);
        if (!ctrl)
          continue;
        kinds[nCtrls] = ClassNameOf(ctrl);
        ctrls[nCtrls++] = ctrl;
      }
    if (IsReadable(gm + OFF_GM_GAMESTATE, 8))
      SyncPointOwner(*(uint8_t **)(gm + OFF_GM_GAMESTATE), p, ctrls, nCtrls, "captured");
    void *mgr = TerritoryScoringManager(gm);
    if (!mgr)
      return;
    int checked = 0;
    for (int i = 0; i < nCtrls; ++i)
      checked += TerCheckFor(mgr, RVA_TER_CHECK_CAPTURED_POINT, ctrls[i]);
    g_ter.captureCalls += checked;
    Logf("conquest scoring: %s captured by team %d -- TerritoryCapturedPoint for %d player(s) of %d capturer(s), %d in range "
         "(%s%s%s)", NameText(((UObjectMin *)cp)->Name) ? NameText(((UObjectMin *)cp)->Name) : "?", team, checked, nCtrls,
         num, nCtrls > 0 ? kinds[0] : "none", nCtrls > 1 ? ", " : "", nCtrls > 1 ? kinds[1] : "");
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("conquest scoring: EXCEPTION 0x%08X after a capture", GetExceptionCode());
  }
}

// Conquest spawns
//
// Player report 2026-10-29 (Skybridge): "I spawned into enemy team twice in
// this match and have seen enemies spawn near ours." Verified in the exe and
// the maps the same day:
//   - Respawns go through YGameMode's player-start chooser 0x36C1A0 (vtable
//     +0x5F0 of every multiplayer mode; "Spawning a pawn for player" 25 times
//     for one player in that match). It takes every active YPlayerStart whose
//     m_team (+0x3F0) is none or the player's team (PC +0xC30), asks the mode
//     whether the start suits it (vtable +0x8B8), then rates them
//     (m_useSpawnScoring, +0x6A3) or, with that off, picks one AT RANDOM.
//   - GameMode_TER_BP is the only mode Blueprint that turns m_useSpawnScoring
//     off, and YGameMode_Territory's +0x8B8 is the shared `mov al,1; ret` stub
//     0x15FBF00, as for every mode but Invasion -- Invasion's own (0x3756A0)
//     admits a start only when its m_gameMode (+0x418) is 1..2 (YGMF_ALL,
//     YGMF_TDM).
//   - Each map's _Territory sublevel places its own starts, tagged
//     m_gameMode YGMF_TER and a team (Skybridge 8 + 8, Gorge 13 + 13; enum
//     YGMF_NONE/ALL/TDM/TE/TER = 0..4, the YPlayerStart ctor 0x5A8E50 defaults
//     to ALL). The persistent level keeps the other modes' starts, all active
//     (ActivateBattlePlayerStarts 0x3B54D0 enables every start that is not an
//     orbit start): MP_Skybridge_P has 90 YGMF_TDM and 47 YGMF_TE starts with
//     NO team, spread over the whole map, so a Conquest respawn landed on a
//     TER start of its own team about 8 times in 160.
// So for a YGameMode_Territory this hides (m_active +0x424 off) every start
// tagged for another mode around the game's own chooser, restoring each one
// after; the rest of the choice is the game's. GUESS: the server build's
// Territory mode filtered like Invasion's, for YGMF_ALL and YGMF_TER; the
// exe has only the stub, but the designers tagged every Conquest start TER
// and switched the rating off. If nothing is left (all of the team's starts
// blocked), the unfiltered choice stands.
#define RVA_GM_CHOOSE_PLAYER_START 0x36C1A0
#define OFF_CLASSPTR_PLAYER_START 0x3E11F80
#define OFF_PS_TEAM 0x3F0
#define OFF_PS_GAME_MODE 0x418
#define OFF_PS_ACTIVE 0x424
#define YGMF_ALL 1
#define YGMF_TER 4
typedef void *(__fastcall *tChoosePlayerStart)(void *gm, void *ctrl);
static tChoosePlayerStart g_origChoosePlayerStart = nullptr;

static bool IsTerritoryMode(void *gm) {
  static void *s_gm = nullptr;
  static bool s_ter = false;
  if (gm != s_gm) {
    s_gm = gm;
    s_ter = gm && ClassChainContains((UObjectMin *)gm, "YGameMode_Territory");
  }
  return s_ter;
}

// The starts are reshaped around the game's own chooser by byte patches
// (m_active, m_onlyFighterJets, m_team), each put back right after.
#define OFF_PS_ONLY_JETS 0x425 // m_onlyFighterJets: the chooser skips such starts
#define YGMF_TE 3
struct StartPatch {
  uint8_t *p;
  uint16_t off;
  uint8_t old;
};
static StartPatch g_startPatches[2048];
static int g_numStartPatches = 0;
static void PatchStart(uint8_t *ps, int off, uint8_t v) {
  if (ps[off] == v || g_numStartPatches >= 2048)
    return;
  g_startPatches[g_numStartPatches++] = {ps, (uint16_t)off, ps[off]};
  ps[off] = v;
}
static void RestoreStarts() {
  while (g_numStartPatches > 0) {
    StartPatch &sp = g_startPatches[--g_numStartPatches];
    sp.p[sp.off] = sp.old;
  }
}
// Every live YPlayerStart; returns how many (at most cap).
static int AllPlayerStarts(uint8_t **out, int cap) {
  void *cls = *(void **)(g_base + OFF_CLASSPTR_PLAYER_START);
  FUObjectArrayMin *arr = GObjects();
  if (!cls || !arr || !arr->Objects)
    return 0;
  int n = 0;
  for (int i = 0; i < arr->NumElements && n < cap; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) ||
        !ObjectIsA(o, cls))
      continue;
    out[n++] = (uint8_t *)o;
  }
  return n;
}

// Conquest: hide every active start tagged for another mode.
static void PrepareConquestStarts(int *hidden, int *ours) {
  static uint8_t *s_all[1024];
  int n = AllPlayerStarts(s_all, 1024);
  *hidden = *ours = 0;
  for (int i = 0; i < n; ++i) {
    uint8_t *ps = s_all[i];
    uint8_t mode = ps[OFF_PS_GAME_MODE];
    if (mode == YGMF_ALL || mode == YGMF_TER) {
      *ours += ps[OFF_PS_ACTIVE] ? 1 : 0;
      continue;
    }
    if (ps[OFF_PS_ACTIVE]) {
      PatchStart(ps, OFF_PS_ACTIVE, 0);
      ++*hidden;
    }
  }
}

static bool IsTeamEliminationMode(void *gm);
static const char *PrepareTeStarts(void *ctrl, int *hidden, int *ours); // Team Elimination section
static void *TePickStart(void *gm, void *ctrl, int *cands, int *inUse, int *nearShip, bool teOnly);

// A joining controller, from its team option (HookSetTeamFromName) until the
// chooser's first call for it: that call is AGameMode::Login's, and a null
// there refuses the join ("Failed to find PlayerStart" on the client, back to
// the hangar). Seen 2026-12-22 in three TDM host logs: "team option: ...
// TEAM=2", "No Available PlayerStart Found!", "Join failure". GUESS: every
// start of the team was blocked by ships at that moment (the chooser's own
// skip rules, 0x36C1A0); a respawn just asks again a second later.
static void *g_joiningController = nullptr;

static void *JoinFallbackStart(void *gm, void *ctrl) {
  void *start = nullptr;
  int cands = 0, inUse = 0, nearShip = 0;
  __try {
    start = TePickStart(gm, ctrl, &cands, &inUse, &nearShip, false);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("join spawns: EXCEPTION picking a start");
  }
  static int s_lines = 0;
  if (s_lines < 16) {
    ++s_lines;
    Logf("join spawns: the game's chooser had no start for joining controller %p -- %s %p (%d candidate(s), "
         "%d in use, %d with a ship within the block radius)",
         ctrl, start ? "picked the one farthest from every ship" : "none to give", start, cands, inUse, nearShip);
  }
  return start;
}

static void *__fastcall HookChoosePlayerStart(void *gm, void *ctrl) {
  bool ter = IsTerritoryMode(gm), te = !ter && IsTeamEliminationMode(gm);
  bool login = ctrl && ctrl == g_joiningController;
  if (login)
    g_joiningController = nullptr;
  if (!ter && !te) {
    void *s = g_origChoosePlayerStart(gm, ctrl);
    return (!s && login) ? JoinFallbackStart(gm, ctrl) : s;
  }
  int hidden = 0, ours = 0;
  const char *rule = "ALL/TER";
  __try {
    if (ter)
      PrepareConquestStarts(&hidden, &ours);
    else
      rule = PrepareTeStarts(ctrl, &hidden, &ours);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("spawns: EXCEPTION 0x%08X shaping the player starts", GetExceptionCode());
  }
  bool patched = g_numStartPatches > 0;
  void *start = g_origChoosePlayerStart(gm, ctrl);
  int cands = -1, inUse = 0, nearShip = 0;
  if (!start && te) {
    __try {
      start = TePickStart(gm, ctrl, &cands, &inUse, &nearShip, true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      Logf("te spawns: EXCEPTION picking a start");
    }
  }
  RestoreStarts();
  bool fallback = false;
  if (!start && patched) {
    fallback = true;
    start = g_origChoosePlayerStart(gm, ctrl);
  }
  static void *s_logGm = nullptr;
  static int s_logged = 0;
  if (s_logGm != gm) {
    s_logGm = gm;
    s_logged = 0;
  }
  __try {
    if (s_logged < 40 || fallback || cands >= 0) {
      ++s_logged;
      uint8_t *ps = (uint8_t *)start;
      const char *nm = ps ? NameText(((UObjectMin *)ps)->Name) : nullptr;
      char why[192] = "";
      if (cands >= 0)
        _snprintf(why, sizeof why,
                  " -- the game's chooser found all %d of the team's starts blocked (%d in use, %d with a ship "
                  "within the block radius)%s",
                  cands, inUse, nearShip, fallback ? "" : "; the mod picked the one farthest from every ship");
      Logf("%s spawns: %s %p -> %s (mode %d, team %d, jets only %d)%s%s; %d start(s) hidden, %d %s start(s) usable",
           ter ? "conquest" : "te", ClassNameOf(ctrl), ctrl, ps ? (nm ? nm : "?") : "none",
           ps ? ps[OFF_PS_GAME_MODE] : -1, ps ? ps[OFF_PS_TEAM] : -1, ps ? ps[OFF_PS_ONLY_JETS] : -1, why,
           fallback ? " -- FALLBACK: no start left under the rule, unfiltered choice" : "", hidden, ours, rule);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  if (!start && login)
    start = JoinFallbackStart(gm, ctrl);
  return start;
}

static void ConquestTick(uint8_t *gm) {
  __try {
    if (!IsReadable(gm + OFF_GM_GAMESTATE, 8) || !IsReadable(gm + OFF_GM_TER_SCORE_INTERVAL, 4))
      return;
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (!gs || !IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) || gs[OFF_GS_GAME_MODE_TYPE] != YGMT_TER ||
        !IsReadable(gs + OFF_GS_TER_SCORE_T1, OFF_GS_TER_VOLUME + 8 - OFF_GS_TER_SCORE_T1))
      return;
    DWORD now = GetTickCount();
    int target = *(int32_t *)(gm + OFF_GM_TER_SCORE_FOR_WINNING);
    if (target <= 0 || target > 1000000)
      target = 2500; // GameMode_TER_BP
    float every = *(float *)(gm + OFF_GM_TER_SCORE_INTERVAL);
    if (!(every >= 1.0f && every <= 600.0f))
      every = 10.0f; // GameMode_TER_BP
    float mult = *(float *)(gm + OFF_GM_TER_SCORE_MULTIPLIER);
    float useMult = (mult > 0.0f && mult <= 100.0f) ? mult : 1.0f;
    int threshold = *(int32_t *)(gm + OFF_GM_TER_SCORE_THRESHOLD);
    uint8_t *vol = *(uint8_t **)(gs + OFF_GS_TER_VOLUME);
    float gw = 0, gh = 0;
    if (vol && IsReadable(vol + OFF_TER_VOLUME_GRID, 8)) {
      gw = *(float *)(vol + OFF_TER_VOLUME_GRID);
      gh = *(float *)(vol + OFF_TER_VOLUME_GRID + 4);
    }
    if (g_ter.gm != gm) {
      memset(&g_ter, 0, sizeof(g_ter));
      g_ter.gm = gm;
      g_ter.lastScore = now;
      g_ter.armedAt = now;
      *(int32_t *)(gs + OFF_GS_TER_SCORE_FOR_WINNING) = target;
      Logf("conquest: match %p -- score rule armed: %d to win, every %.1f s, multiplier %.3f (using %.3f), "
           "threshold %d; territory volume %p grid %.0f x %.0f; m_maxMatchTime %.2f min (+0x884; GameMode_TER_BP "
           "sets none, the other modes 20); territory %% of %s; linking %d; scoring manager %s",
           gm, target, every, mult, useMult, threshold, vol, gw, gh, *(float *)(gm + 0x884),
           "the whole grid",
           gs[0x1E2F], IsReadable(gm + OFF_GM_SCORING_MGR, 8) ? ClassNameOf(*(void **)(gm + OFF_GM_SCORING_MGR)) : "?");
    }
    if (g_ter.ended)
      return;
    // The capture points are set up as soon as they exist, BEFORE the match
    // starts. CHANGED 2026-11-02: this waited for the match to run, and the
    // client's Conquest HUD never showed a point (player report, Gorge 18:19:
    // "A and B don't even show on mini-map", no team base flags, and their own
    // capture of A at 18:22:07 showed nothing). Verified in the exe:
    //   - a client registers a point with its player controller only from
    //     OnRep_StationIndex (0x54FD60 -> the point's vtable +0x5E0 =
    //     0x554680 -> AYPlayerController_TER vtable +0xFD8 = 0x5BEBB0, filed by
    //     m_stationIndex); the point's BeginPlay (0x535660) registers only in
    //     standalone;
    //   - AYPlayerController_TER::SetYPawn (0x5C33E0) hands that list to the
    //     HUD once, on the first pawn (UYHUDWidget_Territory::
    //     PostInitializeFromPC 0x48D330, "received %d capture points"; the
    //     widget's +0x498 flag), and the HUD builds every minimap and viewport
    //     marker, the team bases included, from that copy (0x484040).
    // Players get their first (orbit) pawn during the pre-match countdown, so
    // an index given at match start came after every HUD was built: host log
    // 18:19, first pawn 18:20:25, points indexed 18:21:45. Activating a point
    // early changes nothing on the server: its tick captures only while the
    // match runs (0x55F030), and the score below starts with the match.
    if (!g_ter.pointsReady && !gs[OFF_GS_MATCH_OVER] && now - g_ter.lastPointScan >= 1000) {
      g_ter.lastPointScan = now;
      g_ter.pointsReady = SetUpCapturePoints(gs);
      if (g_ter.pointsReady) {
        Logf("conquest: capture points set up %s the match started", gs[OFF_GS_MATCH_RUNNING] ? "after" : "before");
        if (ConquestCaptureLogEnabled())
          for (int i = 0; i < g_ter.numCps; ++i)
            LogCapturePointTuning(g_ter.cps[i], NameText(((UObjectMin *)g_ter.cps[i])->Name));
      }
    }
    if (!gs[OFF_GS_MATCH_RUNNING] || gs[OFF_GS_MATCH_OVER]) {
      // Test switch for a headless host with no player
      // (dn_host_conquest_smoke.txt): start the match 20 s after arming
      // (AGameMode::StartMatch, vtable +0x660 -- the StartMatch exec thunk
      // 0x1EBD440 jumps there -- then the GameState's match-started setter
      // 0x380F70, which the pre-match countdown would call), so the capture
      // points, the territory map and the score run without anyone joining.
      static int s_smoke = -1;
      if (s_smoke < 0)
        s_smoke = SwitchOn("DN_HOST_CONQUEST_SMOKE", "dn_host_conquest_smoke.txt") ? 1 : 0;
      static void *s_smokeStarted = nullptr;
      if (s_smoke && !gs[OFF_GS_MATCH_OVER] && s_smokeStarted != gm && now - g_ter.armedAt > 20000) {
        s_smokeStarted = gm;
        Logf("conquest: SMOKE -- starting match %p with nobody joined (dn_host_conquest_smoke.txt)", gm);
        ((void(__fastcall *)(void *))(*(void ***)gm)[0x660 / 8])(gm);
        ((void(__fastcall *)(void *, char))(g_base + 0x380F70))(gs, 1);
      }
      g_ter.lastScore = now; // the score clock runs only while the match does
      return;
    }
    if (g_ter.pointsReady && ConquestCaptureLogEnabled()) {
      CaptureWatch(gs, g_ter.cps, g_ter.numCps);
      ShipSpeedLog(gs);
    }
    // Smoke only: 30 s into the match, give the first unlocked point to team 1
    // the way a capture's owner change does (SetCapturePoint), so the sync
    // below runs with nobody joined.
    static void *s_smokeFlipped = nullptr;
    if (g_ter.pointsReady && s_smokeFlipped != gm && now - g_ter.armedAt > 70000 &&
        SwitchOn("DN_HOST_CONQUEST_SMOKE", "dn_host_conquest_smoke.txt"))
      for (int i = 0; i < g_ter.numCps; ++i)
        if (!g_ter.cps[i][OFF_CP_LOCKED]) {
          s_smokeFlipped = gm;
          Logf("conquest: SMOKE -- giving %s to team 1", NameText(((UObjectMin *)g_ter.cps[i])->Name));
          ((tCpSetOwner)(g_base + RVA_CP_SET_OWNER))(g_ter.cps[i], 1);
          break;
        }
    if (g_ter.pointsReady)
      for (int i = 0; i < g_ter.numCps; ++i)
        SyncPointOwner(gs, g_ter.cps[i], nullptr, 0, "owner changed outside a capture");
    // The territory map (+0x1EA8, see above). Before the GameState's first
    // full pass it is empty; the point map stands in until then.
    int t1 = 0, t2 = 0, mapTiles = 0, p1 = 0, p2 = 0, pointTiles = 0, s1 = 0, s2 = 0, ships = 0;
    bool ok = CountTerritoryTiles(gs, OFF_GS_TER_TERRITORY_MAP, &t1, &t2, &mapTiles);
    bool pointsOk = CountTerritoryTiles(gs, OFF_GS_TER_TILE_MAP, &p1, &p2, &pointTiles);
    CountShipTiles(gs, &s1, &s2, &ships);
    if (!ok || mapTiles == 0) {
      ok = pointsOk;
      t1 = p1;
      t2 = p2;
    }
    float total = gw * gh;
    int pct1 = 0, pct2 = 0;
    if (ok && total > 0.0f) {
      pct1 = (int)(100.0f * t1 / total + 0.5f);
      pct2 = (int)(100.0f * t2 / total + 0.5f);
    }
    int32_t *terr = (int32_t *)(gs + OFF_GS_TER_TERRITORY_T1);
    bool changed = terr[0] != pct1 || terr[1] != pct2;
    terr[0] = pct1;
    terr[1] = pct2;
    int32_t *score = (int32_t *)(gs + OFF_GS_TER_SCORE_T1);
    if (now - g_ter.lastScore >= (DWORD)(every * 1000.0f)) {
      g_ter.lastScore = now;
      if (pct1 > threshold)
        score[0] += (int)(pct1 * useMult + 0.5f);
      if (pct2 > threshold)
        score[1] += (int)(pct2 * useMult + 0.5f);
      changed = true;
      int checked = TerContributionPass(gm, gs);
      ++g_ter.contributionTicks;
      g_ter.contributionCalls += checked;
      Logf("conquest: territory T1 %d%% T2 %d%% (%d/%d of %.0f tiles; %d in the territory map, points %d/%d of %d, "
           "ships' own claims %d/%d from %d) -> score T1 %d T2 %d / %d; TerritoryContribution checked for %d ship(s), "
           "best claimed/potential so far %.2f (scores above 0.60)",
           pct1, pct2, t1, t2, total, mapTiles, p1, p2, pointTiles, s1, s2, ships, score[0], score[1], target, checked,
           g_ter.bestPotential);
    } else if (now - g_ter.lastLog > 30000) {
      g_ter.lastLog = now;
      Logf("conquest: territory T1 %d%% T2 %d%% (%d/%d tiles of %.0f, %d in the territory map%s)", pct1, pct2, t1,
           t2, total, mapTiles, ok ? "" : ", map UNREADABLE");
    }
    if (changed)
      ((tActorVoidFn)(*(void ***)gs)[0x580 / 8])(gs); // AActor::ForceNetUpdate
    if (score[0] >= target || score[1] >= target) {
      g_ter.ended = true;
      gs[OFF_GS_WINNING_TEAM] = score[0] > score[1] ? 1 : score[1] > score[0] ? 2 : 3;
      Logf("conquest: team %d reached %d (T1 %d, T2 %d) -- ending the match; TerritoryContribution checks %d over "
           "%d updates (best claimed/potential %.2f), TerritoryCapturedPoint checks %d, point owner syncs %d",
           gs[OFF_GS_WINNING_TEAM], target, score[0], score[1], g_ter.contributionCalls, g_ter.contributionTicks,
           g_ter.bestPotential, g_ter.captureCalls, g_ter.ownerSyncs);
      void **vt = *(void ***)gm;
      ((void(__fastcall *)(void *))vt[VT_GM_END_MATCH / 8])(gm);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("conquest: EXCEPTION 0x%08X in the score tick", GetExceptionCode());
  }
}

// ---------------------------------------------------------------------------
// Bots spawned before the match starts
//
// Operator report 2026-10-08: Conquest and Onslaught bots "just sit still and
// ignore the objective". Verified in the exe the same day:
//   - An NPC controller is born halted (+0xAFA = 1, ctor 0x276EA0) until
//     0x288AE0 starts its AI (see the Onslaught AI ships above).
//   - The scene manager's NPC spawn (0x2693A0) calls 0x288AE0 itself only when
//     the game mode is NOT a YGameMode_Multiplayer (class 0x601440). For the
//     multiplayer modes it leaves the start to the game mode's NPC-spawned
//     handler (vtable +0x978 = 0x378DE0, called only at 0x26A438, in that
//     spawn). That handler starts it only if the match already runs
//     (GameState +0x569), and the pawn's vtable +0x7D8 agrees.
//   - The bots are spawned when the pre-match countdown reaches 50 s, before
//     the match runs. So no one starts them, and they stay halted until they
//     die and respawn mid-match.
// So once a second, while the match runs, every scene-manager NPC (table
// +0x3C0, 0xA8-byte entries, weak pawn +0x8C) whose controller is still halted
// gets exactly what 0x378DE0 would have given it.
#define OFF_SCENE_NPC_PAWN 0x8C
#define VT_PAWN_NPC_AI_OK 0x7D8
typedef bool(__fastcall *tPawnBoolFn)(void *pawn);

// Diagnostic (2026-10-09): two Amirani Onslaught matches logged 47,490 and
// 119,500 "Native NetSerialize ... ReplicatedMovement ... failed" (about 150 a
// second for the last minutes; Gorge 0). FRepMovement fails to pack a location
// or velocity beyond about +-2^19, so an actor left the playable space and its
// movement stopped replicating. The log does not say which actor. This names
// any bot or Onslaught ship that is that far out, or has a NaN position, once
// per actor.
static void ReportFarAway(uint8_t *pawn, const char *what) {
  uint8_t *comp = IsReadable(pawn + 0x198, 8) ? *(uint8_t **)(pawn + 0x198) : nullptr;
  if (!comp || !IsReadable(comp + 0x160, 12))
    return;
  float x = *(float *)(comp + 0x160), y = *(float *)(comp + 0x164), z = *(float *)(comp + 0x168);
  bool bad = x != x || y != y || z != z || fabsf(x) > 500000.f || fabsf(y) > 500000.f || fabsf(z) > 500000.f;
  if (!bad)
    return;
  static void *s_seen[64];
  static int s_n = 0;
  for (int i = 0; i < s_n; ++i)
    if (s_seen[i] == pawn)
      return;
  // Once the list is full, stop: an unlisted actor would otherwise be logged
  // again on every tick.
  if (s_n >= 64)
    return;
  s_seen[s_n++] = pawn;
  Logf("far away: %s %s %p at (%.0f, %.0f, %.0f) -- its movement no longer replicates (RepMovement packing)", what,
       ClassNameOf(pawn), pawn, x, y, z);
}

static void NpcAiStartTick(uint8_t *gm) {
  if (TeHoldBots())
    return; // Team Elimination, before a round: started here once it begins
  __try {
    if (!IsReadable(gm + OFF_GM_GAMESTATE, 8))
      return;
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (!gs || !IsReadable(gs + OFF_GS_MATCH_RUNNING, 2) || !gs[OFF_GS_MATCH_RUNNING] || gs[OFF_GS_MATCH_OVER])
      return;
    uint8_t *sm = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
    if (!sm || !IsReadable(sm + OFF_SCENE_NPCS, 16))
      return;
    uint8_t *data = *(uint8_t **)(sm + OFF_SCENE_NPCS);
    int n = *(int32_t *)(sm + OFF_SCENE_NPCS_COUNT);
    if (!data || n <= 0 || n > 4096 || !IsReadable(data, (size_t)n * NPC_SPAWN_SIZE))
      return;
    void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
    static int s_started = 0;
    // Diagnostic (Conquest, 2026-10-29: bots "standing still 9k meters away
    // from the playable map"): the actor each scene NPC slot spawns at -- the
    // entry's +0x30, whose root component (+0x198) gives the scene manager's
    // spawn transform (0x2693A0) -- once per slot and match.
    static void *s_spawnLogGm = nullptr;
    static uint8_t s_spawnLogged[256];
    if (s_spawnLogGm != gm) {
      s_spawnLogGm = gm;
      memset(s_spawnLogged, 0, sizeof(s_spawnLogged));
    }
    if (IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) && gs[OFF_GS_GAME_MODE_TYPE] == YGMT_TER)
      for (int i = 0; i < n && i < 256; ++i) {
        uint8_t *at = *(uint8_t **)(data + (size_t)i * NPC_SPAWN_SIZE + 0x30);
        if (s_spawnLogged[i] || !at || !IsReadable(at, sizeof(UObjectMin)))
          continue;
        s_spawnLogged[i] = 1;
        uint8_t *comp = IsReadable(at + 0x198, 8) ? *(uint8_t **)(at + 0x198) : nullptr;
        float x = 0, y = 0, z = 0;
        if (comp && IsReadable(comp + 0x160, 12)) {
          x = *(float *)(comp + 0x160);
          y = *(float *)(comp + 0x164);
          z = *(float *)(comp + 0x168);
        }
        void *psCls = *(void **)(g_base + OFF_CLASSPTR_PLAYER_START);
        bool isStart = psCls && ClassIsAncestor(((UObjectMin *)at)->Class, psCls);
        const char *nm = NameText(((UObjectMin *)at)->Name);
        Logf("bots: conquest NPC slot %d spawns at %s (%s%s) (%.0f, %.0f, %.0f) mode %d team %d", i, nm ? nm : "?",
             ClassNameOf(at), isStart ? ", a player start" : "", x, y, z, isStart ? at[OFF_PS_GAME_MODE] : -1,
             isStart ? at[OFF_PS_TEAM] : -1);
      }
    for (int i = 0; i < n; ++i) {
      uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * NPC_SPAWN_SIZE + OFF_SCENE_NPC_PAWN);
      if (!pawn || !IsReadable(pawn + OFF_PAWN_CONTROLLER, 8))
        continue;
      ReportFarAway(pawn, "scene NPC");
      uint8_t *ctrl = *(uint8_t **)(pawn + OFF_PAWN_CONTROLLER);
      if (!ctrl || !IsReadable(ctrl + OFF_NPC_AI_HALTED, 1) || !ctrl[OFF_NPC_AI_HALTED] ||
          !ClassIsAncestor(((UObjectMin *)ctrl)->Class, npcCls))
        continue;
      if (!((tPawnBoolFn)(*(void ***)pawn)[VT_PAWN_NPC_AI_OK / 8])(pawn))
        continue;
      ((tNpcStartAI)(g_base + RVA_NPC_START_AI))(ctrl);
      if (++s_started <= 40)
        Logf("bots: NPC %d %s (%s) was spawned before the match started -- AI started", i, ClassNameOf(pawn),
             ClassNameOf(ctrl));
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bots: EXCEPTION 0x%08X in the NPC AI start tick", GetExceptionCode());
  }
}

// ---------------------------------------------------------------------------
// Veteran / Legendary command ship guns
//
// Operator report 2026-10-08: the command ship shoots in Recruit Onslaught
// but not in Veteran or Legendary. Verified in the cooked files the same day:
//   - The tiers' command ships (GameInfo_Onslaught_BP m_bigCreepClass / Vet /
//     Leg = VH_ONS_AITargetH_Pawn_BP / _Pawn_V_BP / _Pawn_L_BP) carry
//     WP_ONS_AITargetH_weapon01 / 02 / 03.
//   - The three weapon Blueprints are identical except their projectile row,
//     proj01 / 02 / 03. Every field of the three projectile rows matches
//     except the damage: 400/200/100, 700/300/150, 1000/500/200.
//   - DN_Weapons_OTS_DT has a row for weapon01 only. The host gets no tuning
//     (it never logs in), so its weapon groups fall back to the cooked table,
//     and every Veteran / Legendary match logged "Weapon Data for
//     'WP_ONS_AITargetH_weapon02_BP' Couldn't be found": that gun has no
//     weapon row and never fires.
// So when UYWeaponGroup::LoadWeaponDataTableRow (0x518EE0; the row name is the
// FString at +0x2B8, the row is cached at +0x2B0) finds nothing for weapon02 or
// weapon03, it is asked once more under weapon01's name. The weapon row is the
// gun's mechanics. The tier's damage stays in its own projectile row.
// GUESS: weapon02/03's own rows were copies of weapon01's. The three Blueprints
// agree field for field, but the rows themselves are lost.
// Since 2026-11-25 AddCommandShipGunRows puts those copies into the table's
// JSON, so the first lookup finds them; this retry is the safety net, and its
// "command ship gun: no weapon row" line means the rows were not added.
#define RVA_WEAPON_GROUP_LOAD_ROW 0x518EE0
#define OFF_WEAPON_GROUP_ROW_NAME 0x2B8
#define OFF_WEAPON_GROUP_ROW 0x2B0
typedef void *(__fastcall *tWeaponGroupLoadRow)(void *group);
static tWeaponGroupLoadRow g_origWeaponGroupLoadRow = nullptr;

static void *__fastcall HookWeaponGroupLoadRow(void *group) {
  void *row = g_origWeaponGroupLoadRow(group);
  if (row)
    return row;
  uint8_t *g = (uint8_t *)group;
  // The group's own row name, kept so it is put back on EVERY path: left
  // pointing at the static buffer below, the engine would one day free it.
  wchar_t *name = nullptr;
  int32_t num = 0, max = 0;
  bool swapped = false;
  __try {
    name = *(wchar_t **)(g + OFF_WEAPON_GROUP_ROW_NAME);
    if (!name || (lstrcmpW(name, L"WP_ONS_AITargetH_weapon02_BP") != 0 &&
                  lstrcmpW(name, L"WP_ONS_AITargetH_weapon03_BP") != 0))
      return row;
    static wchar_t s_weapon01[] = L"WP_ONS_AITargetH_weapon01_BP";
    num = *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 8);
    max = *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 12);
    swapped = true;
    *(wchar_t **)(g + OFF_WEAPON_GROUP_ROW_NAME) = s_weapon01;
    *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 8) = (int32_t)(sizeof(s_weapon01) / sizeof(wchar_t));
    *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 12) = (int32_t)(sizeof(s_weapon01) / sizeof(wchar_t));
    *(void **)(g + OFF_WEAPON_GROUP_ROW) = nullptr;
    row = g_origWeaponGroupLoadRow(group);
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 4)
      Logf("command ship gun: no weapon row for %S; using WP_ONS_AITargetH_weapon01_BP's -> %p", name, row);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("command ship gun: EXCEPTION 0x%08X", GetExceptionCode());
  }
  if (swapped) {
    *(wchar_t **)(g + OFF_WEAPON_GROUP_ROW_NAME) = name;
    *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 8) = num;
    *(int32_t *)(g + OFF_WEAPON_GROUP_ROW_NAME + 12) = max;
  }
  return row;
}

// ---------------------------------------------------------------------------
// Onslaught ships keep their ability slots through behaviour changes (on;
// dn_host_no_ons_ability_slots.txt turns it off)
//
// Tester 2026-10-30, after the possess fix (6742c5f): "none of this works" --
// command ships launched no jets, assault ships never rammed. Host logs
// 2026-11-01 (Legendary, Amirani): the pawn has its four abilities and the
// fire list its four slots right after possess, yet 549 "fail ability
// index=0/2 : ability set to trigger inexistent pawn ability index=-1" once the
// fighting starts. Verified in the exe:
//   - The fire loop (0x2AA9D0, entries controller +0x860 / count +0x868, 0xD0
//     each) takes the pawn slot from entry +0x08 as it stands while the
//     controller's data asset (+0x710) is null (0x2AAC95); with one set it
//     looks the slot up by the entry's class every time (0x288A10 over
//     +0x870).
//   - On a behaviour change the NPC tick (0x2A9300, by state +0xA38) applies
//     a controller class's values to the controller (0x29C5F0): it copies that
//     class default's fire list over +0x860 (0x278980), m_maxFireDistance
//     (+0x834) and m_maxFireDistanceCreeps (+0x83C) among others, caps the
//     classes by tier (0x2FF860) and looks the slots up (0x288A10) -- but only
//     to build a warning; +0x08 keeps the class default's value. The
//     command ship's parent controller, VH_ONS_AITargetH_Parent_YAICtrl_BP,
//     cooks m_abilityIndex -1 into all four entries (the assault ship's parent
//     too), so after the first change every slot is -1.
// So after each application the slots are looked up again, by class, the way
// the data-asset path does it.
// The function: RVA_ASSIGN_CONTROLLER_RULES, .pdata entry 0x29C5F0-0x29C648 (body in chunks).
// 0x29C5F0 has ONE hook, HookNpcApplyControlValues. It decides whether the
// values are applied at all and then runs HookAssignControllerRules (fire rules
// for players' modules), which calls the game's own function. From 2026-12-15
// to 2026-12-22 each installed its own hook: MinHook refuses a second one on
// the same address, so this one was off (no refusals, no slot look-up, no
// tuning of late-loaded classes; "FAILED to hook RVA 0x29C5F0" in every log).
static void __fastcall HookAssignControllerRules(void *ctrlArg, void *clsArg);

// Onslaught assault / command ship classes, cached so the hot damage hook
// below never looks a name up twice. kind 'H' command ship, 'M' assault ship,
// 0 anything else; tier 0 Recruit (_Pawn_BP), 1 Veteran (_Pawn_V_BP),
// 2 Legendary (_Pawn_L_BP).
struct OnsClassInfo {
  void *cls;
  char kind;
  int tier;
};
static OnsClassInfo s_onsClasses[160];
static volatile LONG s_onsClassCount = 0;

static OnsClassInfo OnsClassOf(void *cls) {
  OnsClassInfo info = {cls, 0, 0};
  if (!cls)
    return info;
  int n = (int)s_onsClassCount;
  for (int i = 0; i < n; ++i)
    if (s_onsClasses[i].cls == cls)
      return s_onsClasses[i];
  const char *name = NameText(((UObjectMin *)cls)->Name);
  if (name && strncmp(name, "VH_ONS_AITarget", 15) == 0 && (name[15] == 'H' || name[15] == 'M')) {
    info.kind = name[15];
    info.tier = strstr(name, "_Pawn_L_") ? 2 : strstr(name, "_Pawn_V_") ? 1 : 0;
  }
  if (n < (int)(sizeof(s_onsClasses) / sizeof(s_onsClasses[0]))) {
    s_onsClasses[n] = info;
    s_onsClassCount = n + 1; // game thread only
  }
  return info;
}

// ---------------------------------------------------------------------------
// Bots: another ship type's controller values are refused (all modes), and
// the bot tuning of the hosted mode (mmogbrain's Game modes page).
//
// How a bot thinks (cooked assets + exe, 2026-11-16): a bot's AI controller
// is a Blueprint of YNPCAIController, one per ship type and mode
// (AIShips_<mode>_{Rec,Vet,Leg}: VH_STD_DreadMediumStandard_Behavior_...). Its
// graph switches between sibling classes that only carry other numbers
// (UnderFire, Flee, SkirmishShort, Escort) by queueing a behaviour whose
// m_newControlValues names the class; NextBehaviour (0x28E340) takes the next
// behaviour of the controller's scene entry and 0x29C5F0 copies that class's
// default object (class +0xF8) onto the live controller, fire list included.
//
// 1. Refused: values of another ship family. Host logs, 2026-11-16: in 46 of
//    the last 60 Team Deathmatch hosts the game logged
//      "VH_TDM_SniperLightHunter_Flee_YAICtrl_BP_C: controller assigned by
//       behavior tree does not have ability activation rules for all
//       abilities of ship DreadnoughtMediumT4 ...: abilitiesIndexesInUse: ."
//    -- a light sniper's flee values on dreadnoughts (about 80% of the
//    cases), assault, support and scout ships, none of whose abilities that
//    fire list can use. It is what the Onslaught guard below already refuses
//    for command ships. Which queue hands a ship the sniper's behaviour is
//    NOT traced; no controller Blueprint names a class of another family
//    (all 450 cooked controllers checked), so a refused application is never
//    one a Blueprint asked for. A family is the class right under
//    VH_YAICtrl_BP_C or the native class: VH_Dread_YAICtrl_BP_C,
//    VH_Sniper_..., VH_Assault_... . Refused only when BOTH classes have one
//    and they differ; the ship keeps the values it has.
//
// 2. Tuning: three percentages for the hosted mode (GET /battle/bots?mode=,
//    the host's -GameMode=; DN_BOT_TUNE=aim,reaction,abilities overrides it
//    for a test host), applied to the default objects of the controller
//    classes, which is where every spawned controller and every later change
//    of values copies from:
//      aim        m_shootBaseOffset (+0x8AC) and m_shootDistOffset (+0x8B0):
//                 the miss radius is base + distance * dist (0x2B23B0), and
//                 the same pair for the secondary weapon.
//      reaction   m_perceptReactTimeBase/Rand, m_reacquireTargetBaseTime/
//                 RandomTime. GUESS: meaning read from the names.
//      abilities  m_chancePerCheck (+0xB4 of each 0xD0-byte m_fireAbilities
//                 entry, as the struct registers it at 0x848500), capped at
//                 100. GUESS: a percent chance per check.
//    100/100/100 (the original game) touches nothing. Property offsets come
//    from the engine's reflection; the two the exe was read for must match
//    or nothing is changed.
static int PropOffset(UObjectMin *obj, const char *name);
#define OFF_UCLASS_DEFAULT_OBJECT 0xF8 // as 0x29C5F0 reads the values class
#define OFF_NPC_SHOOT_BASE_OFFSET 0x8AC
#define NPC_FIRE_ABILITY_CHANCE 0xB4

// The ship family of a controller class, or nullptr (not an NPC controller,
// or the shared base itself). Cached: a miss costs name lookups.
static void *NpcControllerFamily(void *cls) {
  struct Entry {
    void *cls, *family;
  };
  static Entry s_cache[1024];
  static int s_n = 0; // game thread only
  static void *s_baseBp = nullptr;
  if (!cls)
    return nullptr;
  for (int i = 0; i < s_n; ++i)
    if (s_cache[i].cls == cls)
      return s_cache[i].family;
  void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
  void *family = nullptr;
  UObjectMin *c = (UObjectMin *)cls;
  for (int depth = 0; c && npcCls && depth < 32 && IsReadable(c, OFF_USTRUCT_SUPER + 8); ++depth) {
    UObjectMin *sup = *(UObjectMin **)((uint8_t *)c + OFF_USTRUCT_SUPER);
    if (!sup)
      break;
    if (!s_baseBp && sup != npcCls && IsReadable(sup, sizeof(UObjectMin))) {
      const char *sn = NameText(sup->Name);
      if (sn && !strcmp(sn, "VH_YAICtrl_BP_C"))
        s_baseBp = sup;
    }
    if (sup == npcCls || sup == s_baseBp) {
      family = (c == s_baseBp) ? nullptr : c;
      break;
    }
    c = sup;
  }
  if (s_n < (int)(sizeof(s_cache) / sizeof(s_cache[0])))
    s_cache[s_n++] = Entry{cls, family};
  return family;
}

struct BotTune {
  int aim, reaction, abilities; // percent of the game's own values
  int state;                    // 0 not asked, 1 original (nothing to do), 2 tuning, -1 layout unexpected
  int tries;
  int offAim[4], offReaction[4], offFire;
  void *done[1024]; // default objects already scaled
  int nDone, nFire;
};
static BotTune g_botTune = {100, 100, 100, 0, 0, {-1, -1, -1, -1}, {-1, -1, -1, -1}, -1, {}, 0, 0};

static void BotTuneLoad() {
  BotTune &t = g_botTune;
  char env[64] = {0}, mode[32] = {0}, body[64] = {0};
  int a = 100, r = 100, b = 100;
  const char *from = "mmogbrain";
  const wchar_t *cmd = GetCommandLineW();
  const wchar_t *p = cmd ? wcsstr(cmd, L"-GameMode=") : nullptr;
  for (int i = 0; p && i < 30 && p[10 + i] && p[10 + i] != L' '; ++i)
    mode[i] = (p[10 + i] < 128 && (isalnum((int)p[10 + i]) || p[10 + i] == L'_')) ? (char)p[10 + i] : '_';
  if (GetEnvironmentVariableA("DN_BOT_TUNE", env, sizeof(env)) > 0 && sscanf_s(env, "%d,%d,%d", &a, &r, &b) == 3) {
    from = "DN_BOT_TUNE";
  } else {
    char path[96];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/bots?mode=%s", mode);
    if (!mode[0] || !HttpGetLoopback(path, body, sizeof(body)) || sscanf_s(body, "%d %d %d", &a, &r, &b) != 3) {
      if (++t.tries < 3)
        return; // asked again on the next tick
      Logf("bot tuning: no answer for mode \"%s\" (GET /battle/bots); the bots keep the game's own values", mode);
      t.state = 1;
      return;
    }
  }
  auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; };
  t.aim = clamp(a, 0, 300);
  t.reaction = clamp(r, 10, 300);
  t.abilities = clamp(b, 10, 500);
  t.state = (t.aim == 100 && t.reaction == 100 && t.abilities == 100) ? 1 : 2;
  Logf("bot tuning: aim error %d%%, reaction time %d%%, ability use %d%% (%s, mode \"%s\")%s", t.aim, t.reaction,
       t.abilities, from, mode, t.state == 1 ? " -- the original game, nothing is changed" : "");
}

// Scales one controller class's default object, once.
static void BotTuneDefaultObject(uint8_t *cdo) {
  BotTune &t = g_botTune;
  if (t.state != 2 || !cdo)
    return;
  for (int i = 0; i < t.nDone; ++i)
    if (t.done[i] == cdo)
      return;
  if (t.nDone >= (int)(sizeof(t.done) / sizeof(t.done[0])) || !IsReadable(cdo, 0xB10))
    return;
  if (t.offFire < 0) { // first class: the layout, from reflection
    static const char *kAim[4] = {"m_shootBaseOffset", "m_shootDistOffset", "m_shootSecondaryBaseOffset",
                                  "m_shootSecondaryDistOffset"};
    static const char *kReact[4] = {"m_perceptReactTimeBase", "m_perceptReactTimeRand", "m_reacquireTargetBaseTime",
                                    "m_reacquireTargetRandomTime"};
    for (int i = 0; i < 4; ++i) {
      t.offAim[i] = PropOffset((UObjectMin *)cdo, kAim[i]);
      t.offReaction[i] = PropOffset((UObjectMin *)cdo, kReact[i]);
    }
    t.offFire = PropOffset((UObjectMin *)cdo, "m_fireAbilities");
    bool ok = t.offAim[0] == OFF_NPC_SHOOT_BASE_OFFSET && t.offAim[1] == OFF_NPC_SHOOT_BASE_OFFSET + 4 &&
              t.offFire == OFF_NPC_FIRE_ABILITIES;
    for (int i = 0; i < 4; ++i)
      ok = ok && t.offAim[i] > 0 && t.offAim[i] < 0xB00 && t.offReaction[i] > 0 && t.offReaction[i] < 0xB00;
    Logf("bot tuning: controller layout aim +0x%X +0x%X +0x%X +0x%X, reaction +0x%X +0x%X +0x%X +0x%X, fire list +0x%X%s",
         t.offAim[0], t.offAim[1], t.offAim[2], t.offAim[3], t.offReaction[0], t.offReaction[1], t.offReaction[2],
         t.offReaction[3], t.offFire, ok ? "" : " -- NOT the layout the exe was read for; nothing is changed");
    if (!ok) {
      t.state = -1;
      return;
    }
  }
  t.done[t.nDone++] = cdo;
  auto scale = [](float *v, int pct, float cap) {
    if (*v > 0.0f && *v < 1.0e9f) { // unset (0) and "never" sentinels stay
      float n = *v * (float)pct / 100.0f;
      *v = (cap > 0.0f && n > cap) ? cap : n;
    }
  };
  float aimWas = *(float *)(cdo + t.offAim[0]), reactWas = *(float *)(cdo + t.offReaction[0]);
  for (int i = 0; i < 4; ++i) {
    scale((float *)(cdo + t.offAim[i]), t.aim, 0.0f);
    scale((float *)(cdo + t.offReaction[i]), t.reaction, 0.0f);
  }
  int rules = 0;
  uint8_t *fe = *(uint8_t **)(cdo + t.offFire);
  int fc = *(int32_t *)(cdo + t.offFire + 8);
  if (fe && fc > 0 && fc <= 256 && IsReadable(fe, (size_t)fc * NPC_FIRE_ABILITY_SIZE))
    for (int i = 0; i < fc; ++i) {
      float *chance = (float *)(fe + (size_t)i * NPC_FIRE_ABILITY_SIZE + NPC_FIRE_ABILITY_CHANCE);
      if (*chance > 0.0f && *chance <= 100.0f) {
        scale(chance, t.abilities, 100.0f);
        ++rules;
      }
    }
  t.nFire += rules;
  if (t.nDone <= 12) {
    const char *cn = IsReadable(((UObjectMin *)cdo)->Class, sizeof(UObjectMin)) ? NameText(((UObjectMin *)cdo)->Class->Name) : nullptr;
    Logf("bot tuning: %s -- aim base %.0f -> %.0f, react base %.2f -> %.2f s, %d of %d ability rules scaled", cn ? cn : "?",
         aimWas, *(float *)(cdo + t.offAim[0]), reactWas, *(float *)(cdo + t.offReaction[0]), rules, fc > 0 ? fc : 0);
  }
}

// Every loaded controller class, every few seconds: the mode's bot set loads
// with the map, long before the first bot spawns, and anything loaded later
// is caught here or by the hook below, before its values are copied.
// ---------------------------------------------------------------------------
// Bots counter an unbalanced enemy team (2026-12-14, operator: "if all players
// play healers the AI can counter them with other ships like artillery").
//
// AYGameMode_Multiplayer::GetRandSpawnForNPC (0x371B50) picks each bot's ship
// from its bot list entry's spawn IDs: classes under the per-class cap
// (gm+0x988) on the bot's OWN team, then the team's tier, then at random. It
// never looks at the other team. When the enemy team's PLAYERS lean on one
// class -- at least 2 of them in it, and at least half of the enemy players --
// the mod keeps the game's tier and cap but swaps the pick for a counter of
// that class: a ship of the same tier from the same entry, of a counter class
// still under the cap on the bot's team. Otherwise the game's pick stands.
// Every swap is logged ("bot class: ...").
//
// Class index (0x303E30, from EYShipClass): 0 Dreadnought, 1 Corvette,
// 2 Artillery Cruiser, 3 Tactical Cruiser, 4 Destroyer -- the order the game
// logs its class counts in.
//
// GUESS: the counter table below is a game-design choice (no source in the
// game data), e.g. healers (Tactical) are answered by Artillery (burst from
// range) and Corvettes (dive). Adjust here.
static const char *kClassName[5] = {"Dreadnought", "Corvette", "Artillery", "Tactical", "Destroyer"};
static const int kCounters[5][2] = {
    {2, 4}, // Dreadnought <- Artillery, Destroyer
    {4, 3}, // Corvette    <- Destroyer, Tactical
    {1, 4}, // Artillery   <- Corvette, Destroyer
    {2, 1}, // Tactical    <- Artillery, Corvette
    {0, 2}, // Destroyer   <- Dreadnought, Artillery
};
// The modes whose bots get players' fits, tactics and focus fire: Team
// Deathmatch and Turbo TDM since 2026-12-14, every mode with two teams of ships
// since 2026-12-22 (operator: "add the ai improvements we made for Team Death
// match to the other game modes too"). Their controllers are children of the
// standard ones (VH_TE_, VH_TER_, VH_ONS_ <- VH_STD_), so the same variables
// apply, and they lacked fire rules for their own modules, which only come with
// a player's fit: 780 "does not have ability activation rules" in 12 Onslaught
// matches and 1022 in 12 on the proving ground, 0 in Team Deathmatch.
// Not Havoc and the PvE episodes: their waves are designed enemies.
static bool BotAiMode(int type) {
  switch (type) {
  case YGMT_TDM: case YGMT_TURBO_TDM: case YGMT_POD_TDM: case YGMT_TEAM_ELIMINATION:
  case YGMT_TER: case YGMT_INVASION: case YGMT_BOOTCAMP:
    return true;
  }
  return false;
}

static int g_humanClasses[3][5];  // per team: players per class (PlayersTick)
static int8_t g_botClass[512];    // per bot list entry: class of its current or last ship, -1 none
static void *g_botClassGm = nullptr;

static int ShipClassIndex(int eyShipClass) {
  switch (eyShipClass) {
  case 1: case 6: case 7: return 0;
  case 2: case 8: case 9: return 1;
  case 3: case 10: case 11: return 2;
  case 4: case 12: case 13: return 3;
  case 5: case 14: case 15: return 4;
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Bot tactics against an unbalanced enemy team (2026-12-14, operator: "they
// need to change tactics if the enemy team is not in balance").
//
// A bot's tactics are the variables of its Behavior blueprint (VH_STD_ / VH_TDM_
// *_Behavior_YAICtrl_BP, read from the cooked defaults): its decision graph
// picks charge / skirmish / hit-and-run / avoid / ambush / escape from them,
// e.g. MaximumDistanceToAmbushSupport (how far it goes after a Tactical
// Cruiser, 30-40k), HitAndRunEngageDistance, AvoidOptimalDist, GroupedRange,
// SelfDamagedStateHealthPercentage (when it runs). When the enemy team's
// players lean on one class -- the same rule as the class choice: at least 2
// of them and at least half -- every living bot of the other team gets that
// profile's factors on its blueprint's own values; otherwise (and when it
// changes back) the blueprint's own values. Per live controller, every 3 s,
// in the modes of BotAiMode; a field a bot type does not have is skipped.
//
// GUESS: the meaning of each variable is read from its name, and the factors
// are a design choice. Whether bots then visibly fight differently is for a
// played match to show.
struct TacticField {
  const char *name;
  float factor;
};
struct TacticProfile {
  const char *name;
  TacticField f[16];
};
// Per profile, factors for the variables each bot type's Behavior blueprint
// has (cooked defaults, 2026-12-14): Dreadnought GroupedRange,
// PerceptIsolated/GroupedEnemyRange, isolatedRange, damgedHealthPercentage,
// targetDamagedMaxRange; Destroyer Avoid*Dist, AquireWeakEnemyMaxRange,
// CloseEnemyStateDistance, DamagedStateHealthPercentage; Artillery snipe*Dist,
// CloseEnemyStateDistance, DamagedRunAway_*, DamagedStateHealthPercentage,
// targetDamagedMaxRange; Tactical MostDamagedNear/FarRange,
// SelfDamagedStateHealthPercentage, CloseEnemyStateDistance; Corvette ambush
// per enemy class, hit-and-run, isolated enemies, LongRangeApproach,
// HealthPercentageToTriggerRecoverBehavior. A name a bot type does not have is
// skipped, so one list serves all five.
static const TacticProfile kTactics[5] = {
    // enemy players mostly Dreadnoughts: stay out of their reach, stay together
    {"keep range vs dreadnoughts",
     {{"GroupedRange", 0.7f}, {"damgedHealthPercentage", 1.2f},                                    // Dreadnought
      {"AvoidMinimalDist", 1.3f}, {"AvoidOptimalDist", 1.3f},                                       // Destroyer
      {"snipeOptimalDist", 1.2f}, {"targetDamagedMaxRange", 1.2f},                                  // Artillery (+Dread)
      {"SelfDamagedStateHealthPercentage", 1.2f},                                                   // Tactical
      {"MaximumDistanceToAmbushDamagedEnemy", 1.5f}, {}}},                                          // Corvette
    // mostly Corvettes: stay grouped, react to them sooner
    {"group up vs corvettes",
     {{"GroupedRange", 0.6f},                                                                       // Dreadnought
      {"AvoidOptimalDist", 0.8f}, {"AquireWeakEnemyMaxRange", 1.3f}, {"CloseEnemyStateDistance", 1.4f}, // Destroyer/Artillery/Tactical
      {"DamagedRunAway_OptimalDistance", 1.3f},                                                     // Artillery
      {"MostDamagedNearRange", 1.3f},                                                               // Tactical
      {"MaximumDistanceToAmbushScout", 1.5f}, {}}},                                                 // Corvette
    // mostly Artillery: close the distance, go after the isolated ones
    {"close in on artillery",
     {{"PerceptIsolatedEnemyRange", 1.3f}, {"isolatedRange", 1.3f},                                // Dreadnought
      {"AvoidMinimalDist", 0.6f}, {"AvoidOptimalDist", 0.6f},                                       // Destroyer
      {"snipeOptimalDist", 1.2f}, {"snipeMaxDist", 1.2f},                                           // Artillery: counter-snipe from further
      {"CloseEnemyStateDistance", 1.2f},                                                            // Tactical/Destroyer
      {"HitAndRunEngageDistance", 1.5f}, {"LongRangeApproach_AbortDistance", 0.6f},
      {"IsolatedEnemyRange", 1.3f}, {}}},                                                           // Corvette
    // mostly Tactical Cruisers (healers): pressure -- hunt them and the damaged, retreat later
    {"pressure the healers",
     {{"damgedHealthPercentage", 1.4f}, {"targetDamagedMaxRange", 1.3f},                          // Dreadnought/Artillery
      {"AquireWeakEnemyMaxRange", 1.6f}, {"AvoidOptimalDist", 0.8f}, {"DamagedStateHealthPercentage", 0.7f}, // Destroyer/Artillery
      {"SelfDamagedStateHealthPercentage", 0.8f},                                                   // Tactical
      {"MaximumDistanceToAmbushSupport", 2.0f}, {"HitAndRunEngageDistance", 1.3f},
      {"HealthPercentageToTriggerRecoverBehavior", 0.75f}, {}}},                                   // Corvette
    // mostly Destroyers: keep them at range, retreat earlier
    {"kite the destroyers",
     {{"GroupedRange", 0.7f},                                                                       // Dreadnought
      {"AvoidOptimalDist", 1.2f},                                                                   // Destroyer
      {"snipeMinDist", 1.3f}, {"snipeOptimalDist", 1.3f}, {"CloseEnemyStateDistance", 1.3f},
      {"DamagedStateHealthPercentage", 1.3f},                                                       // Artillery
      {"SelfDamagedStateHealthPercentage", 1.3f}, {"MostDamagedFarRange", 1.2f},                    // Tactical
      {"HitAndRundDisengageDistance", 1.3f}, {"HealthPercentageToTriggerRecoverBehavior", 1.25f}, {}}}, // Corvette
};
// Every field any profile sets (so a profile that drops a field puts it back).
static const char *kTacticFields[] = {
    "GroupedRange", "damgedHealthPercentage", "targetDamagedMaxRange", "PerceptIsolatedEnemyRange", "isolatedRange",
    "AvoidMinimalDist", "AvoidOptimalDist", "AquireWeakEnemyMaxRange", "CloseEnemyStateDistance",
    "DamagedStateHealthPercentage", "snipeMinDist", "snipeOptimalDist", "snipeMaxDist", "DamagedRunAway_OptimalDistance",
    "SelfDamagedStateHealthPercentage", "MostDamagedNearRange", "MostDamagedFarRange",
    "MaximumDistanceToAmbushDamagedEnemy", "MaximumDistanceToAmbushScout", "MaximumDistanceToAmbushSupport",
    "HitAndRunEngageDistance", "HitAndRundDisengageDistance", "LongRangeApproach_AbortDistance", "IsolatedEnemyRange",
    "HealthPercentageToTriggerRecoverBehavior"};
#define TACTIC_FIELD_COUNT ((int)(sizeof kTacticFields / sizeof kTacticFields[0]))

// Offsets of the tactic fields on one controller class (-1: absent or not a
// float), cached per class.
struct TacticClass {
  void *cls;
  int off[TACTIC_FIELD_COUNT];
};
static TacticClass g_tacticClasses[96];
static const TacticClass *TacticClassFor(UObjectMin *obj) {
  void *cls = obj->Class;
  for (auto &c : g_tacticClasses)
    if (c.cls == cls)
      return &c;
  for (auto &c : g_tacticClasses) {
    if (c.cls)
      continue;
    c.cls = cls;
    for (int k = 0; k < TACTIC_FIELD_COUNT; ++k) {
      c.off[k] = -1;
      for (UObjectMin *cl = obj->Class; cl && IsReadable(cl, 0x40) && c.off[k] < 0;
           cl = *(UObjectMin **)((uint8_t *)cl + OFF_USTRUCT_SUPER))
        for (UObjectMin *f = *(UObjectMin **)((uint8_t *)cl + 0x38); f && IsReadable(f, 0x58); f = *(UObjectMin **)((uint8_t *)f + 0x28)) {
          const char *fn = NameText(f->Name);
          if (fn && !strcmp(fn, kTacticFields[k])) {
            if (!strcmp(ClassNameOf(f), "FloatProperty"))
              c.off[k] = (int)*(uint32_t *)((uint8_t *)f + 0x50);
            break;
          }
        }
    }
    int found = 0;
    for (int k = 0; k < TACTIC_FIELD_COUNT; ++k)
      found += c.off[k] > 0;
    const char *cn = NameText(((UObjectMin *)cls)->Name);
    Logf("bot tactics: %s has %d of %d tactic fields", cn ? cn : "?", found, TACTIC_FIELD_COUNT);
    return &c;
  }
  return nullptr;
}

static int g_tacticProfile[3] = {-2, -2, -2}; // per team: -1 none, 0-4 kTactics; -2 not decided yet
static void *g_tacticGm = nullptr;

static void BotTacticsTick(uint8_t *gm) {
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (s_last && now - s_last < 3000)
    return;
  s_last = now;
  __try {
    uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
    if (!gs || !IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1))
      return;
    int type = gs[OFF_GS_GAME_MODE_TYPE];
    if (!BotAiMode(type))
      return;
    if (g_tacticGm != gm) {
      g_tacticGm = gm;
      g_tacticProfile[1] = g_tacticProfile[2] = -2;
    }
    // A profile per team, from the OTHER team's players.
    int profile[3] = {-1, -1, -1};
    for (int team = 1; team <= 2; ++team) {
      int enemy = 3 - team, total = 0, top = 0;
      for (int c = 0; c < 5; ++c) {
        total += g_humanClasses[enemy][c];
        if (g_humanClasses[enemy][c] > g_humanClasses[enemy][top])
          top = c;
      }
      int topN = g_humanClasses[enemy][top];
      if (topN >= 2 && topN * 2 >= total)
        profile[team] = top;
      if (profile[team] != g_tacticProfile[team]) {
        if (profile[team] >= 0)
          Logf("bot tactics: team %d -- enemy players lean on %s (%d of %d): profile \"%s\"", team,
               kClassName[top], topN, total, kTactics[profile[team]].name);
        else if (g_tacticProfile[team] >= 0)
          Logf("bot tactics: team %d -- enemy team balanced again: the bots' own values", team);
        g_tacticProfile[team] = profile[team];
      }
    }
    void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
    FUObjectArrayMin *arr = GObjects();
    if (!npcCls || !arr || !arr->Objects)
      return;
    for (int i = 0; i < arr->NumElements; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class ||
          !ObjectIsA(o, npcCls))
        continue;
      uint8_t *ctrl = (uint8_t *)o;
      uint8_t *pawn = IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr;
      if (!pawn || !IsReadable(pawn + OFF_SHIP_TEAM, 1))
        continue;
      int team = pawn[OFF_SHIP_TEAM];
      if (team != 1 && team != 2)
        continue;
      const TacticClass *tc = TacticClassFor(o);
      uint8_t *cdo = *(uint8_t **)((uint8_t *)o->Class + OFF_UCLASS_DEFAULT_OBJECT);
      if (!tc || !cdo)
        continue;
      for (int k = 0; k < TACTIC_FIELD_COUNT; ++k) {
        int off = tc->off[k];
        if (off <= 0 || !IsReadable(cdo + off, 4) || !IsReadable(ctrl + off, 4))
          continue;
        float factor = 1.0f;
        if (profile[team] >= 0)
          for (const TacticField &f : kTactics[profile[team]].f)
            if (f.name && !strcmp(f.name, kTacticFields[k]))
              factor = f.factor;
        float want = *(float *)(cdo + off) * factor;
        if (*(float *)(ctrl + off) != want)
          *(float *)(ctrl + off) = want;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot tactics: EXCEPTION 0x%08X; tactics left as they are", GetExceptionCode());
  }
}

static void BotTuneTick(uint8_t *gm) {
  (void)gm;
  BotTune &t = g_botTune;
  if (t.state == 0)
    BotTuneLoad();
  if (t.state != 2)
    return;
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (s_last && now - s_last < 5000)
    return;
  s_last = now;
  __try {
    void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
    FUObjectArrayMin *arr = GObjects();
    if (!npcCls || !arr || !arr->Objects)
      return;
    int before = t.nDone;
    for (int i = 0; i < arr->NumElements; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      // Default objects only (pointer checks; no name lookups in this loop).
      if (!o || !(o->Flags & RF_CDO_OR_ARCHETYPE) || !o->Class || o->Class == npcCls ||
          *(void **)((uint8_t *)o->Class + OFF_UCLASS_DEFAULT_OBJECT) != o || !ObjectIsA(o, npcCls))
        continue;
      BotTuneDefaultObject((uint8_t *)o);
      if (t.state != 2)
        return;
    }
    if (t.nDone != before)
      Logf("bot tuning: %d controller classes tuned so far (%d ability rules)", t.nDone, t.nFire);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot tuning: EXCEPTION 0x%08X while scanning controller classes; tuning stopped", GetExceptionCode());
    t.state = -1;
  }
}

// True when valuesClass belongs to another ship family than ctrl (logged).
static bool RefuseForeignControlValues(void *ctrl, void *valuesClass, void *caller) {
  __try {
    void *own = NpcControllerFamily(((UObjectMin *)ctrl)->Class);
    void *theirs = NpcControllerFamily(valuesClass);
    if (!own || !theirs || own == theirs)
      return false;
    static volatile LONG s_refused = 0;
    LONG n = InterlockedIncrement(&s_refused);
    if (n <= 40 || n % 100 == 0) {
      uint8_t *c = (uint8_t *)ctrl;
      uint8_t *pawn = *(uint8_t **)(c + OFF_CONTROLLER_PAWN);
      const char *vn = NameText(((UObjectMin *)valuesClass)->Name);
      Logf("bot controller: REFUSED %s for %s flying %s (refusal %ld, caller RVA 0x%llX, scene index %d, behaviour %d) "
           "-- another ship type's values; the ship keeps its own",
           vn ? vn : "?", ClassNameOf(ctrl), pawn ? ClassNameOf(pawn) : "no pawn", n,
           (unsigned long long)((uintptr_t)caller - g_base), *(int32_t *)(c + OFF_NPC_SCENE_INDEX),
           c[OFF_NPC_BEHAVIOUR_STATE]);
    }
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Only Onslaught's own assault / command ship controllers may be applied to
// those ships. Host log 2026-11-01 (Legendary, Amirani): at 19:58, a second
// after the game spawned one of its bots, the team 1 command ship's fire list
// held a SNIPER controller's abilities (AB_SN_Pri_FireMode_Rapid_Ability_T5,
// ...), every slot -1 -- it never launched a jet again, and the 549 errors
// were its Rapid fire mode and missile entries. The application's callers:
// NextBehaviour (0x28E340: the next behaviour of the scene entry at the
// controller's OWN index, +0xAAC), the scene's per-entry advance (0x2685F0,
// the entry's weak pawn), the NPC tick (states 17-19) and the SetProperties
// node. Which one carried the sniper's class is not traced: AddNPCSpawn
// (0x23A280) only appends, and the game's bot spawns (InternalAddNpcSpawn
// 0x374550) take fresh entries. So a foreign class is refused and logged with
// its caller and the ship's scene index.
static void __fastcall HookNpcApplyControlValues(void *ctrl, void *valuesClass) {
  void *caller = __builtin_return_address(0);
  if (ctrl && valuesClass) {
    __try {
      uint8_t *pawn = *(uint8_t **)((uint8_t *)ctrl + OFF_CONTROLLER_PAWN);
      OnsClassInfo info = pawn ? OnsClassOf(((UObjectMin *)pawn)->Class) : OnsClassInfo{};
      const char *vn = NameText(((UObjectMin *)valuesClass)->Name);
      if (info.kind && !(vn && strncmp(vn, "VH_ONS_AITarget", 15) == 0)) {
        static volatile LONG s_refused = 0;
        if (InterlockedIncrement(&s_refused) <= 40) {
          uint8_t *c = (uint8_t *)ctrl;
          void *loc = *(void **)(c + 0xA48); // behaviour m_location, as the callers copied it
          const char *ln = loc ? NameText(((UObjectMin *)loc)->Name) : nullptr;
          Logf("onslaught abilities: REFUSED %s for %s %p (caller RVA 0x%llX, scene index %d, behaviour %d, "
               "location %s) -- it would replace the ship's own fire list",
               vn ? vn : "?", ClassNameOf(pawn), pawn, (unsigned long long)((uintptr_t)caller - g_base),
               *(int32_t *)(c + OFF_NPC_SCENE_INDEX), c[OFF_NPC_BEHAVIOUR_STATE], ln ? ln : "none");
        }
        return;
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
  if (ctrl && valuesClass) {
    if (RefuseForeignControlValues(ctrl, valuesClass, caller))
      return;
    // A class loaded after the last scan: tuned before its values are copied.
    if (g_botTune.state == 2 && IsReadable((uint8_t *)valuesClass + OFF_UCLASS_DEFAULT_OBJECT, 8)) {
      __try {
        BotTuneDefaultObject(*(uint8_t **)((uint8_t *)valuesClass + OFF_UCLASS_DEFAULT_OBJECT));
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
    }
  }
  HookAssignControllerRules(ctrl, valuesClass);
  if (!ctrl || !valuesClass)
    return;
  __try {
    uint8_t *pawn = *(uint8_t **)((uint8_t *)ctrl + OFF_CONTROLLER_PAWN);
    if (!pawn)
      return;
    OnsClassInfo info = OnsClassOf(((UObjectMin *)pawn)->Class);
    if (!info.kind)
      return;
    int fc = *(int32_t *)((uint8_t *)ctrl + OFF_NPC_FIRE_ABILITIES + 8);
    uint8_t *fe = *(uint8_t **)((uint8_t *)ctrl + OFF_NPC_FIRE_ABILITIES);
    char before[64] = "", after[64] = "";
    int nb = 0, na = 0;
    for (int i = 0; fe && i < fc && i < 8; ++i)
      nb += snprintf(before + nb, sizeof(before) - nb, "%s%d", i ? "," : "",
                     *(int32_t *)(fe + (size_t)i * NPC_FIRE_ABILITY_SIZE + 8));
    int found = ResolveNpcFireAbilities(pawn, ctrl);
    for (int i = 0; fe && i < fc && i < 8; ++i)
      na += snprintf(after + na, sizeof(after) - na, "%s%d", i ? "," : "",
                     *(int32_t *)(fe + (size_t)i * NPC_FIRE_ABILITY_SIZE + 8));
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 40) {
      const char *vn = NameText(((UObjectMin *)valuesClass)->Name);
      Logf("onslaught abilities: %s applied to %s %p (caller RVA 0x%llX) -- fire list slots %s -> %s "
           "(%d of %d found), max fire distance %.0f",
           vn ? vn : "?", ClassNameOf(pawn), pawn, (unsigned long long)((uintptr_t)caller - g_base),
           before[0] ? before : "none", after[0] ? after : "none", found, fc, *(float *)((uint8_t *)ctrl + 0x834));
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("onslaught abilities: EXCEPTION 0x%08X after applying controller values", GetExceptionCode());
  }
}

// ---------------------------------------------------------------------------
// Command ship gun damage, measured (on; dn_host_no_ons_gun_log.txt turns the
// log off -- the hook itself stays, for the fair-play damage check)
//
// Tester 2026-10-30: "Legendary Command Ship hits way weaker now. Though it
// may have longer range of around 5km, while before it was about 3km?" The
// cooked data says the opposite of weaker: the three tiers' guns differ only
// in their projectile rows, 400/200/100 (Recruit), 700/300/150 (Veteran),
// 1000/500/200 (Legendary) for the high / medium / low bands, high up to
// 6000 units and medium up to 12000 (DN_Projectile_OTS_DT); the controller
// fires out to m_maxFireDistance, 20000 by the native default (ctor 0x276EA0)
// since neither command ship controller Blueprint overrides it. Which of the
// gun's two rows (weapon row 75 flat, projectile row as above) the host
// applies is not settled statically, so this measures it: every hit a
// command ship lands, through YPawn::TakeDamage (0x59BAF0; float damage,
// FDamageEvent&, instigating controller, damage causer -> damage dealt), is
// summed per tier, victim kind and distance band, and logged every 30 s.
#define RVA_PAWN_TAKE_DAMAGE 0x59BAF0
typedef float(__fastcall *tPawnTakeDamage)(void *pawn, float damage, void *evt, void *instigator, void *causer);
static tPawnTakeDamage g_origPawnTakeDamage = nullptr;
static bool g_onsGunLog = true; // dn_host_no_ons_gun_log.txt clears it

struct OnsGunBand {
  int hits;
  double asked, dealt;
};
static OnsGunBand s_onsGun[3][2][3]; // tier, victim (0 player ship, 1 other), band (<6000, <12000, beyond)
static float s_onsGunMaxDist[3];
static ULONGLONG s_onsGunNextLog = 0;

static void FlushOnsGunLog() {
  static const char *tiers[3] = {"Recruit", "Veteran", "Legendary"};
  for (int t = 0; t < 3; ++t)
    for (int v = 0; v < 2; ++v) {
      OnsGunBand *b = s_onsGun[t][v];
      int hits = b[0].hits + b[1].hits + b[2].hits;
      if (!hits)
        continue;
      char buf[256];
      int n = 0;
      static const char *bands[3] = {"<6000", "6000-12000", ">12000"};
      for (int k = 0; k < 3; ++k)
        if (b[k].hits)
          n += snprintf(buf + n, sizeof(buf) - n, " %s: %d hits, avg %.0f asked / %.0f dealt;", bands[k],
                        b[k].hits, b[k].asked / b[k].hits, b[k].dealt / b[k].hits);
      Logf("onslaught gun: %s command ship -> %s, %d hits in 30 s --%s max distance %.0f", tiers[t],
           v == 0 ? "player ships" : "AI ships", hits, buf, s_onsGunMaxDist[t]);
    }
  memset(s_onsGun, 0, sizeof(s_onsGun));
  memset(s_onsGunMaxDist, 0, sizeof(s_onsGunMaxDist));
}

static void DamageCheckHit(void *victimPawn, float asked, float dealt, void *instigator);

static void CloakedHit(void *pawn, float damage, void *instigator, void *causer);
static float __fastcall HookPawnTakeDamage(void *pawn, float damage, void *evt, void *instigator, void *causer) {
  if (pawn && damage > 0.0f)
    CloakedHit(pawn, damage, instigator, causer); // before: damage can break the cloak
  float dealt = g_origPawnTakeDamage(pawn, damage, evt, instigator, causer);
  if (pawn)
    DamageCheckHit(pawn, damage, dealt, instigator); // fair-play damage counters
  if (!g_onsGunLog || !instigator || !pawn)
    return dealt;
  __try {
    uint8_t *shooter = *(uint8_t **)((uint8_t *)instigator + OFF_CONTROLLER_PAWN);
    if (!shooter)
      return dealt;
    OnsClassInfo info = OnsClassOf(((UObjectMin *)shooter)->Class);
    if (info.kind != 'H')
      return dealt;
    float a[3], b[3];
    uint8_t *ca = *(uint8_t **)(shooter + OFF_ACTOR_ROOT_COMPONENT);
    uint8_t *cb = *(uint8_t **)((uint8_t *)pawn + OFF_ACTOR_ROOT_COMPONENT);
    float dist = -1.0f;
    if (ca && cb) {
      memcpy(a, ca + OFF_COMP_WORLD_LOC, sizeof(a));
      memcpy(b, cb + OFF_COMP_WORLD_LOC, sizeof(b));
      dist = sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    }
    void *victimCtrl = *(void **)((uint8_t *)pawn + OFF_PAWN_CONTROLLER);
    int v = victimCtrl && strstr(ClassNameOf(victimCtrl), "PlayerCtrl") ? 0 : 1;
    int band = dist < 6000.0f ? 0 : dist < 12000.0f ? 1 : 2;
    OnsGunBand &g = s_onsGun[info.tier][v][band];
    g.hits++;
    g.asked += damage;
    g.dealt += dealt;
    if (dist > s_onsGunMaxDist[info.tier])
      s_onsGunMaxDist[info.tier] = dist;
    ULONGLONG now = GetTickCount64();
    if (!s_onsGunNextLog)
      s_onsGunNextLog = now + 30000;
    else if (now >= s_onsGunNextLog) {
      s_onsGunNextLog = now + 30000;
      FlushOnsGunLog();
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return dealt;
}

// ---------------------------------------------------------------------------
// Player ship physics
//
// Verified 2026-09-24 (disassembly + live memory while the operator flew):
//   - Ship inputs reach the host (ServerUpdateThrottle/Steering/VerticalState
//     -> m_replicatedState +0x210, copied to +0x228.. for non-local ships at
//     0x5C92E5): the host read throttle 1.0 / steering -1.0 as pressed.
//   - The force builder 0x5C8C00 skips ALL forces for a ship that is not
//     locally controlled (+0x488 = owner->IsLocallyControlled(), set at
//     0x5C4910 -- false for every human player on any server) when +0x489 is
//     set, unless the ship is near and in front of the LOCAL player's camera
//     (+0x498 distance squared, +0x49C view dot, cvar via 0x5B9B40). A client
//     optimisation: don't simulate remote ships nobody is looking at.
//   - +0x489 is written only here, and only when the world has a first local
//     player controller. A real dedicated server has none, so every ship is
//     simulated. Our host is the game exe and has one (player 256, parked at the
//     orbit camera), so player ships ~73,000 units away were never simulated:
//     the host copy only drifted, and every server correction (e.g. on firing)
//     snapped the client back -- "position resets and I can't move".
//   - Clearing +0x489 live (scratchpad fixnow.py) made the host copy follow the
//     inputs at once: accelerate, turn, climb; the operator confirmed no resets.
//
// So after the original runs, the flag is cleared again: the host behaves like
// the dedicated server it stands in for. Locally controlled ships (AI) return
// early in the original and are untouched.
typedef void(__fastcall *tVehicleViewCull)(void *movementComp);
static tVehicleViewCull g_origVehicleViewCull = nullptr;

static void __fastcall HookVehicleViewCull(void *movementComp) {
  g_origVehicleViewCull(movementComp);
  uint8_t *mc = (uint8_t *)movementComp;
  if (mc[OFF_VMC_LOCALLY_CONTROLLED] == 0 && mc[OFF_VMC_VIEW_CULLED] != 0) {
    mc[OFF_VMC_VIEW_CULLED] = 0;
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 8)
      Logf("ship physics: movement component %p is a remote player's ship; "
           "cleared the local-camera physics cull so the host simulates it",
           movementComp);
  }
}

// ---------------------------------------------------------------------------
// Cut The Lifeline (scoring event 37), 2026-12-22. "Destroy a ship that healed
// a teammate moments ago": when a player's ship is destroyed, the scorer
// 0x3ECB80 asks each of the victim's teammates whether the VICTIM healed them
// in the last seconds -- a name -> time map on the player state (interface at
// +0x4C8: slot +0x50 writes, +0xD0 asks). The only writer, the heal function
// 0x59CDA0, stores the HEALED ship's own player there, so the answer is always
// no and nobody ever got the ribbon (0 in every result). After a heal that did
// something, the healer's name is written too, read as the scorer reads the
// victim's (vtable +0x560 of the controller, GetHumanReadableName). Players
// only: the scorer ignores bots as victims.
#define RVA_PAWN_HEAL 0x59CDA0 // (pawn, amount, event, instigating controller, causer)
#define OFF_PAWN_PRI 0x3E0
#define OFF_PRI_SCORING_IFACE 0x4C8
typedef float(__fastcall *tPawnHeal)(void *pawn, float amount, void *evt, void *healer, void *causer);
static tPawnHeal g_origPawnHeal = nullptr;
static float PawnHealthNow(void *pawn); // with the Conquest code
static void NoteHealer(uint8_t *pawn, uint8_t *healer) {
  if (!IsReadable(pawn + OFF_PAWN_PRI, 8) || !IsReadable(healer, sizeof(UObjectMin)) ||
      !ClassChainContains((UObjectMin *)healer, "PlayerController"))
    return;
  uint8_t *pri = *(uint8_t **)(pawn + OFF_PAWN_PRI);
  if (!pri || !IsReadable(pri + OFF_PRI_SCORING_IFACE, 8) || !IsReadable(healer + OFF_PC_PLAYER_STATE, 8) ||
      *(uint8_t **)(healer + OFF_PC_PLAYER_STATE) == pri || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo"))
    return;
  struct {
    wchar_t *text;
    int32_t len, max;
  } name = {};
  ((void *(__fastcall *)(void *, void *))(*(void ***)healer)[0x560 / 8])(healer, &name);
  if (name.text && name.len > 1) {
    FNameMin fname{};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&fname, name.text, 1);
    uint8_t *iface = pri + OFF_PRI_SCORING_IFACE;
    ((void(__fastcall *)(void *, void *))(*(void ***)iface)[0x50 / 8])(iface, &fname);
    static int s_logged = 0;
    if (s_logged++ < 5)
      Logf("lifeline: a player healed player state %p -> healer noted for Cut The Lifeline", pri);
  }
  if (name.text)
    ((void(__fastcall *)(void *))(g_base + 0xBFC9C0))(name.text); // FMemory::Free
}
static float __fastcall HookPawnHeal(void *pawn, float amount, void *evt, void *healer, void *causer) {
  float before = healer ? PawnHealthNow(pawn) : 0;
  float r = g_origPawnHeal(pawn, amount, evt, healer, causer);
  if (healer && PawnHealthNow(pawn) > before) {
    __try {
      NoteHealer((uint8_t *)pawn, (uint8_t *)healer);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      Logf("lifeline: EXCEPTION noting a healer");
    }
  }
  return r;
}

// ---------------------------------------------------------------------------
// Turbo TDM modifiers (TurboTDM hosts only). From PR #80, addresses re-checked
// 2026-10-16.
//
// Turbo TDM's whole effect is three feats on every ship. DN_GameModifiers_DT
// row YGMT_TURBO_TDM: m_feats "ModifierSpeed;ModifierDamage;ModifierFireRate",
// m_affectedTeam YHMAT_ALL (the only row with feats; YGMT_TDM's is empty).
// DN_Feats_Custom_Modifiers_OTS_DT: ModifierSpeed +600% forward/reverse, +300%
// vertical/steer; ModifierDamage +50%; ModifierFireRate -50% cooldowns/reloads.
// Nothing on the host applied them (the code that handed the row's feats to
// ships was in the original server build), so Turbo TDM played as plain TDM.
//
// 0x34BB30 (.pdata 0x34BB30-0x34BCFC): the feats component's setup -- reads
// its owner (+0xA8), binds "&UYFeatsComponent::OnPawnPossessed". After it, the
// row's feats are added with the game's own AddFeat body 0x337850(comp, FName)
// (.pdata 0x337850-0x337953; exec thunk 0x73EDF0 is registered as "AddFeat"
// and reads one FName). On the authority it adds locally; the AddFeatServer
// RPC (0x5DFC40) is only taken when the caller lacks authority.
// VERIFIED live 2026-10-16: feats added on every ship (player + bots), and the
// client moved faster and smoothly (operator: "faster and smooth no stutter").
#define RVA_FEATS_COMPONENT_BEGIN 0x34BB30
#define RVA_FEATS_ADD_FEAT 0x337850
typedef void(__fastcall *tFeatsBegin)(void *featsComp);
typedef bool(__fastcall *tAddFeat)(void *featsComp, uint64_t featName);
static tFeatsBegin g_origFeatsBegin = nullptr;

// Changed 2026-12-22 (operator: keep our buffs, add the missing ones). The same
// table has ModifierTurbo, which no row names: the speed and damage of the two
// feats above plus -50% module cooldown, +250% projectile speed and Buff(Turbo),
// the HUD icon (DN_BuffTypeIcons_DT has a Turbo row). It replaces ModifierSpeed
// and ModifierDamage, which would otherwise count twice (+1200%, +100%).
// ModifierFireRate stays by the operator's choice: the April 2021 update took
// the fire rate and reload buff out of Turbo, and ModifierTurbo has neither.
#define TURBO_FIRE_RATE_FEAT L"ModifierFireRate"
static const wchar_t *const kTurboTdmFeats[] = {L"ModifierTurbo", TURBO_FIRE_RATE_FEAT};

static bool HostIsTurboTDM() {
  const wchar_t *cmd = GetCommandLineW();
  return cmd && wcsstr(cmd, L"-GameMode=TurboTDM ") != nullptr;
}

// Havoc records every ship's feats component here, for the boosts its
// players buy between waves (HavocApplyBoosts).
static void RecordFeatsComp(void *pawn, void *comp);
static bool g_featsHavoc = false;

static void __fastcall HookFeatsBegin(void *featsComp) {
  g_origFeatsBegin(featsComp);
  uint8_t *fc = (uint8_t *)featsComp;
  void *owner = IsReadable(fc + OFF_COMPONENT_OWNER, 8) ? *(void **)(fc + OFF_COMPONENT_OWNER) : nullptr;
  if (!owner || !ClassChainContains((UObjectMin *)owner, "Pawn"))
    return;
  if (g_featsHavoc || g_featsTurbo)
    RecordFeatsComp(owner, featsComp);
  if (!g_featsTurbo)
    return;
  static volatile LONG s_logged = 0;
  bool logIt = InterlockedIncrement(&s_logged) <= 16;
  for (const wchar_t *feat : kTurboTdmFeats) {
    FNameMin name{};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&name, feat, 1 /* FNAME_Add */);
    bool ok = false;
    __try {
      ok = ((tAddFeat)(g_base + RVA_FEATS_ADD_FEAT))(featsComp, *(uint64_t *)&name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      Logf("turbo modifiers: AddFeat(%ls) faulted on %p", feat, featsComp);
      return;
    }
    if (logIt || !ok)
      Logf("turbo modifiers: AddFeat(%ls) on %s -> %s", feat, ClassNameOf(owner),
           ok ? "added" : "FAILED");
  }
}

// ---------------------------------------------------------------------------
// Stack overflow at match end (always on)
//
// Verified 2026-09-24 by scraping the overflowed game-thread stack of a host
// that died as a proving-ground match was won (Wine: EXCEPTION_STACK_OVERFLOW
// c00000fd): one 12-frame loop repeated ~3,884 times --
//   exec ClientSetPlayerRestrictions (0x746B40) -> _Implementation (0x5743B0)
//   -> SetPlayerRestrictions (0x5954F0) -> ClientSetPlayerRestrictions RPC
//   (0x5E5B80) -> ProcessEvent ... -> exec 0x746B40 -> ...
// 0x5954F0 applies the restrictions locally only if the world's net mode is
// Standalone/Client (0x1CDB7C0 -> UNetDriver::GetNetMode) or world+0x840 == 3;
// on any server it sends the client RPC instead. For a remote player that RPC
// goes over the wire and the loop never forms. Our host also has a LOCAL
// player (256, the game exe cannot run without one), and a client RPC on a
// local controller executes in-process -- straight back into 0x5954F0, which
// sends it again. The shipping servers had no local player, so this never
// fired there. The same applies whether the host reports LISTEN or DEDICATED.
//
// The guard lets the first call through and drops a nested one on the same
// thread: nesting here can only be that local loop. Remote players are
// unaffected (their RPC is sent, not executed here).
typedef void(__fastcall *tClientSetPlayerRestrictions)(
    void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t);
static tClientSetPlayerRestrictions g_origClientSetPlayerRestrictions = nullptr;

static void __fastcall HookClientSetPlayerRestrictions(
    void *pc, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
    uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11,
    uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16,
    uint64_t a17, uint64_t a18) {
  static thread_local int s_depth = 0;
  if (s_depth > 0) {
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 3)
      Logf("restrictions: dropped a re-entrant ClientSetPlayerRestrictions on "
           "controller %p (the local player's RPC loop that overflowed the "
           "stack at match end)",
           pc);
    return;
  }
  ++s_depth;
  g_origClientSetPlayerRestrictions(pc, a2, a3, a4, a5, a6, a7, a8, a9, a10,
                                    a11, a12, a13, a14, a15, a16, a17, a18);
  --s_depth;
}

// The guard above is not enough on its own: on 2026-09-28 three hosts
// (14:07, 14:19, 20:25) still overflowed at match end, each right after the
// guard dropped ONE nested call -- clean match ends show it firing twice. So
// the loop also runs through a path the _Implementation guard does not see.
// This cuts it at its source instead: the ClientSetPlayerRestrictions RPC stub
// (0x5E5B80, 18 args like the body -- this, 3 register bools, 14 stack slots)
// does nothing for a controller WITHOUT a network connection (PC+0x5A8 null),
// i.e. the host's own local player, whose "client RPC" would execute
// in-process and re-enter SetPlayerRestrictions. Remote players' RPCs go out
// unchanged. The local player is the host's spectator; its restrictions are
// never shown to anyone.
// ---------------------------------------------------------------------------
// ClientApplyRespawnFilter re-entrancy guard (not switchable)
//
// THE end-of-match stack overflow (~40% of matches, ~3 ms after EndMatch).
// Found 2026-09-29 by a stack probe (since removed), which caught the cycle live:
//
//   0x28D6FB -> 0x5E5107 -> 0x41723D -> 0x744B7C -> 0xD1878B -> 0xD5B430 ->
//   0xD5B2A4 -> 0x28D6FB -> ...        (862 repetitions in 512 KB of stack)
//
// 0x5E50C0 is the RPC stub of ClientApplyRespawnFilter (its FName global
// 0x3E10168 is initialised at 0xCD48D). CORRECTION 2026-10-15: that global is
// initialised from L"ClientAddAchievement" (0xCD486); ClientApplyRespawnFilter
// is the next one (0xCD4A6). The stub is ClientAddAchievement on the scoring
// component; the loop and the guard are unchanged (see the live ribbons). It calls ProcessEvent (0xD5B180), which
// runs the exec thunk (0x744AF0) and the body 0x4171E0: that adds the filter's
// value to this+0x1F0 and then, when the object's net check (0x141839880)
// returns 1 -- which it does on this host, which reports itself DEDICATED --
// forwards the same filter to the client by calling the stub again. For a
// REMOTE player that is a network RPC and ends there; for the host's own
// LOCAL player it executes in-process and calls the stub again, forever. The
// same shape as the ClientSetPlayerRestrictions loop above.
//
// The guard drops only a NESTED call on the same thread: the first call
// always goes through, so remote players get their RPC unchanged, and the
// local player's in-process copy runs once.
#define RVA_CLIENT_APPLY_RESPAWN_FILTER_RPC 0x5E50C0
typedef void(__fastcall *tClientApplyRespawnFilter)(void *self, void *filter);
static tClientApplyRespawnFilter g_origClientApplyRespawnFilter = nullptr;
static __declspec(thread) int t_respawnFilterDepth = 0;

static void __fastcall HookClientApplyRespawnFilter(void *self, void *filter) {
  if (t_respawnFilterDepth > 0) {
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 3)
      Logf("respawn filter: dropped a nested ClientApplyRespawnFilter on %p (the "
           "local player's in-process RPC loop that overflowed the stack at match end)",
           self);
    return;
  }
  ++t_respawnFilterDepth;
  g_origClientApplyRespawnFilter(self, filter);
  --t_respawnFilterDepth;
}

// ---------------------------------------------------------------------------
// The end-of-match stack probe and the host crash handler that lived here
// were removed 2026-11-01. Both were off on the live hosts since 2026-10-08
// (the probe preceded two host crashes, 09:50 TDM and 12:06 PodTDM); the
// probe had done its job, finding the ClientAddAchievement loop above.

#define RVA_CLIENT_SET_PLAYER_RESTRICTIONS_RPC 0x5E5B80
static tClientSetPlayerRestrictions g_origClientSetPlayerRestrictionsRPC = nullptr;

static void __fastcall HookClientSetPlayerRestrictionsRPC(
    void *pc, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
    uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11,
    uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16,
    uint64_t a17, uint64_t a18) {
  bool local = false;
  __try {
    local = pc && *(void **)((uint8_t *)pc + OFF_PC_NETCONNECTION) == nullptr;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    local = false;
  }
  if (local) {
    static volatile LONG s_logged = 0;
    if (InterlockedIncrement(&s_logged) <= 3)
      Logf("restrictions: skipped the ClientSetPlayerRestrictions RPC to the host's "
           "local controller %p (it would execute in-process and loop)", pc);
    return;
  }
  g_origClientSetPlayerRestrictionsRPC(pc, a2, a3, a4, a5, a6, a7, a8, a9, a10,
                                       a11, a12, a13, a14, a15, a16, a17, a18);
}

// ---------------------------------------------------------------------------
// End-of-match screen
//
// Verified 2026-09-25 from a client log + the exe: the client's end-of-match
// stage graph runs Init -> FadeToBlack -> UnloadSublevels -> LoadLevel ->
// LoadContent -> SetupUIWidgets and stops there, on a black screen. That stage
// (0x34B7E0) reads PC+0x3E0 (the AYPlayerReplicationInfo) and waits for
// PRI+0x7E0: if clear it binds to the PRI+0x5E0 delegate and waits; once set it
// moves on to stage 7. The only writer of +0x7E0 is 0x5B0240, the
// ClientSetTopPlayerMatchStats(TArray<FYPlayerMatchStat>) body (exec thunk
// 0x747180, vtable slot 0x6A8), which copies the array to PRI+0x7D0, sets the
// flag and broadcasts.
//
// Nothing in this exe SENDS that RPC: the FName global it would be called by
// (0x3E102F8) is referenced only by its own startup initializer (full .text
// scan). The server code that ranked players at match end lived in the
// separate server build, like the loadout lookup. So the mod sends it, at the
// moment the host starts a player's end-of-match flow: right after the
// ClientStartEndOfMatchTransition RPC stub (0x5E5D70, UYPlayerOrbitComponent,
// the only sender; FindFunctionChecked 0xD57C90 + ProcessEvent vtable 0x1A8,
// read from that stub), on the same controller's PRI.
//
// The array is sent EMPTY: the handler only copy-assigns it (0x410B60), and
// ranking stats is data the host does not have. The MVP page shows no
// entries rather than invented ones.
#define RVA_CLIENT_START_EOM_TRANSITION 0x5E5D70
#define RVA_FIND_FUNCTION_CHECKED 0xD57C90
#define RVA_FNAME_CLIENT_SET_TOP_PLAYER_MATCH_STATS 0x3E102F8
#define OFF_PC_ORBIT_COMPONENT 0xBE8 // AYPlayerController::m_orbitComponent
#define OFF_PC_PLAYER_STATE 0x3E0
#define VT_PROCESS_EVENT 0x1A8

typedef void(__fastcall *tClientStartEomTransition)(void *orbitComp);
static tClientStartEomTransition g_origClientStartEomTransition = nullptr;
typedef void *(__fastcall *tFindFunctionChecked)(void *obj, uint64_t name);
typedef void(__fastcall *tProcessEventVirt)(void *obj, void *fn, void *parms);

// ---------------------------------------------------------------------------
// Match result -> mmogbrain
//
// Added 2026-09-26. The original backend paid XP and credits from a result the
// server build reported; nothing in this exe does, so no match ever paid
// anything. At the same moment the eom stats go out -- once per connected
// player, as that player's end-of-match flow starts -- this reads the player's
// numbers from the host and sends them to mmogbrain's loopback
// GET /battle/result, which is idempotent per (match, player).
//
// Field offsets and types from the AYPlayerReplicationInfo property
// registration (0x140647C00: m_kills/m_deaths/m_assists are IntProperty,
// damage is the FloatProperty constructor shared with m_rawDamageReceived*,
// m_team a ByteProperty), AYGameState m_finalMatchResult +0x56B (EYMatchResult:
// 1 team 1, 2 team 2, 3 draw). The game state is reached PRI -> Outer (level)
// -> Outer (world) -> UWorld::GameState +0x58, and checked by class name.
// NOT verified live: whether m_finalMatchResult is already set when the
// transition starts. A 0 is reported as-is (mmogbrain pays it as a loss and
// logs outcome=unknown), which is the line to look for.
#define OFF_PRI_KILLS 0x848
#define OFF_PRI_DEATHS 0x850
#define OFF_PRI_ASSISTS 0x858
#define OFF_PRI_DAMAGE_WEAPONS 0x908
#define OFF_PRI_DAMAGE_ABILITIES 0x90C
#define OFF_PRI_DAMAGE_RECEIVED 0x910     // m_totalDamageReceived (SDK)
#define OFF_PRI_RAW_DAMAGE_RECEIVED 0x918 // m_rawDamageReceivedTotal (SDK)
#define OFF_PRI_SHIELD_DAMAGE_RECEIVED 0x920 // m_totalDamageReceivedOnShield (SDK)
#define OFF_PRI_TEAM 0x940
// Statistics screen figures (2026-10-15), from the SDK dump like the rest:
// m_score IntProperty, m_totalHealingDone FloatProperty. NOT verified live.
#define OFF_PRI_SCORE 0x7FC
#define OFF_PRI_HEALING 0x924
// AYPlayerController::m_team (SDK: Net, 0x0C30). FIXED 2026-09-27: the first
// reported match read PRI m_team = 0 (YT_NONE; EYTeam is NONE 0, TEAM1 1,
// TEAM2 2 per its registration 0x140697ED0) on a proving-ground host, so a won
// match was paid as a loss. The controller's copy is the fallback. Offset from
// the SDK dump, which matched every PRI/GameState offset verified live
// (0x654, 0x848, 0x56B); this one is NOT yet verified live.
#define OFF_PC_TEAM 0xC30
#define OFF_WORLD_GAMESTATE 0x58
#define OFF_GS_FINAL_MATCH_RESULT 0x56B
#define OFF_USTRUCT_SUPER 0x30

static bool ClassChainContains(UObjectMin *obj, const char *needle) {
  UObjectMin *cls = IsReadable(obj, sizeof(UObjectMin)) ? obj->Class : nullptr;
  for (int depth = 0; cls && depth < 8; ++depth) {
    if (!IsReadable(cls, OFF_USTRUCT_SUPER + 8))
      return false;
    const char *n = NameText(cls->Name);
    if (n && strstr(n, needle))
      return true;
    cls = *(UObjectMin **)((uint8_t *)cls + OFF_USTRUCT_SUPER);
  }
  return false;
}

static uint8_t *GameStateForPRI(uint8_t *pri) {
  UObjectMin *level = ((UObjectMin *)pri)->Outer;
  UObjectMin *world = IsReadable(level, sizeof(UObjectMin)) ? level->Outer : nullptr;
  if (!IsReadable(world, OFF_WORLD_GAMESTATE + 8))
    return nullptr;
  uint8_t *gs = *(uint8_t **)((uint8_t *)world + OFF_WORLD_GAMESTATE);
  if (!IsReadable(gs, OFF_GS_FINAL_MATCH_RESULT + 1) ||
      !ClassChainContains((UObjectMin *)gs, "GameState"))
    return nullptr;
  return gs;
}

// -MatchID=<id> from the host's command line (dn-dedicated passes it).
static bool MatchIDFromCommandLine(char *out, size_t outLen) {
  out[0] = 0;
  const wchar_t *cmd = GetCommandLineW();
  const wchar_t *p = cmd ? wcsstr(cmd, L"MatchID=") : nullptr;
  if (!p)
    return false;
  p += 8;
  size_t n = 0;
  while (p[n] && p[n] != L' ' && p[n] != L'"' && p[n] != L'?' && p[n] != L'&' &&
         n + 1 < outLen) {
    wchar_t c = p[n];
    out[n] = (c < 128 && (isalnum((int)c) || c == L'-' || c == L'_' || c == L'.'))
                 ? (char)c : '_';
    ++n;
  }
  out[n] = 0;
  return n > 0;
}

static int s_round = 0;

static void WriteEomRewards(uint8_t *pri, const char *body, const char *match);

// ---------------------------------------------------------------------------
// Original match XP
//
// mmogbrain now serves the ORIGINAL scoring table (the operator's datamine of
// the 1.11.1 / 1.12.0 tables, data/scoring/ScoringTable.json), XP and credits
// per event included. The host awards them itself, verified 2026-10-07:
// AYPlayerReplicationInfo::AssignScoringReward 0x5AD140 (one caller,
// 0x5B3170: rcx = the PRI, rdx = the event's reward record) runs on the
// server (role +0x148 == 3) and adds
//   score   rec[3] + rec[4]   to the PRI's score
//   XP      rec[5] + rec[6]   to the XP manager (AddMatchShipXP 0x3EB680 /
//                             AddMatchShipXPToAllShips 0x3EBA00)
//   credits rec[7] + rec[8]   (0x5ABDC0)
// with rec[0] the EYScoringEventID. Summing the XP from the XP manager would
// count "to all ships" events once per ship, so the record is summed here,
// per player, and reported with the match result (event_xp / event_credits);
// mmogbrain pays its XP from it instead of the placeholder formula.
#define RVA_ASSIGN_SCORING_REWARD 0x5AD140
typedef void(__fastcall *tAssignScoringReward)(void *pri, int32_t *reward);
static tAssignScoringReward g_origAssignScoringReward = nullptr;

// EYScoringEventID ordinals (Invalid = 75); see mmogbrain scoringEventIDs.
#define SCORING_EVENT_COUNT 76
struct EventTotals {
  void *pri;
  int64_t xp, credits;
  int events;
  // How often each scoring event fired for this player, rewarded or not, for
  // mmogbrain's ribbons (one per EventsForRibbon occurrences). The host
  // counts events too (0x431660) but never awards a ribbon itself: its reward
  // path builds only event achievements (0x5A9D30 type 1).
  uint16_t counts[SCORING_EVENT_COUNT];
};
static EventTotals g_eventTotals[128] = {};
// The counts of the last totals taken for the match result, per player: the
// end-of-match stats page is built seconds later (BuildPlayerMatchStats).
static struct {
  void *pri;
  DWORD at;
  uint16_t counts[SCORING_EVENT_COUNT];
} g_takenEventCounts[64] = {};
static int g_takenEventNext = 0;
static SRWLOCK g_eventTotalsLock = SRWLOCK_INIT;

// ---------------------------------------------------------------------------
// Ribbons announced in the match. Added 2026-10-15.
//
// A ribbon never showed during a match (operator: "ribbons dont get rewarded
// in matches"), although mmogbrain awards them from ev= after it. The host's
// reward path (0x426DC0) builds only a type-1 (event) achievement (0x5A9D30
// is called with 1), adds it to the scoring component's event list
// (0x4135A0) and, when the component's net check 0x141839880 says 1, sends it
// to the player with ClientAddAchievement -- the RPC stub 0x5E50C0 (its FName
// global 0x3E10168 is initialised from L"ClientAddAchievement" at 0xCD486;
// the respawn-filter guard further down hooks the same stub). Type 2 is the
// ribbon: 0x5A9D30 fills it from the RIBBON half of the record, and 0x413740
// is the component's ribbon list. Nothing in this exe ever builds one; the
// original server build did.
//
// So, the original rule: when a player's count of an event reaches a
// multiple of the row's EventsForRibbon (the same floor(count/n) mmogbrain
// pays), the mod builds the type-2 achievement and sends it exactly as the
// host sends type 1. The ribbon values per mode come from mmogbrain
// (GET /battle/ribbons?mode=, loaded when the match table is built).
// Achievement layout (0x1C, from 0x5A9D30 and the RPC's 0x1C-byte copy):
//   +0x00 u8 type (1 event, 2 ribbon)   +0x04 i32 EYScoringEventID
//   +0x08 u8 1, +0x09..0x0B 0           +0x0C score  +0x10 XP  +0x14 credits
//   +0x18 i32 the ship's precast loadout id (record [2] = PRI +0x654)
// The scoring component is AYPlayerReplicationInfo::m_scoringEventComponent
// (+0x928, SDK). NOT verified live.
#define RVA_CLIENT_ADD_ACHIEVEMENT_RPC 0x5E50C0
#define RVA_COMPONENT_ADD_RIBBON 0x413740
#define RVA_COMPONENT_NET_CHECK 0x1839880
#define OFF_PRI_SCORING_COMPONENT 0x928
#define OFF_PRI_PRECAST_LOADOUT 0x654
#define SCORING_EVENT_MATCH_END 40
struct RibbonRule {
  int n, score, xp, credits;
};
static RibbonRule g_ribbonRules[SCORING_EVENT_COUNT] = {};
// The ribbon rows for the match's scoring mode, from mmogbrain.
static void LoadRibbonRules(const wchar_t *mode) {
  char m[24] = {0}, path[96], body[4096];
  for (int i = 0; i < 20 && mode && mode[i]; ++i)
    m[i] = (mode[i] < 128 && (isalnum((int)mode[i]) || mode[i] == L'_')) ? (char)mode[i] : '_';
  _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/ribbons?mode=%s", m);
  if (!HttpGetLoopback(path, body, sizeof(body))) {
    Logf("ribbons: GET %s failed; no ribbons announced in this match", path);
    return;
  }
  RibbonRule rules[SCORING_EVENT_COUNT] = {};
  int loaded = 0;
  for (char *line = body; line && *line;) {
    char *next = strchr(line, '\n');
    if (next)
      *next++ = 0;
    int ord, n, sc, xp, cr;
    if (sscanf_s(line, "%d %d %d %d %d", &ord, &n, &sc, &xp, &cr) == 5 && ord >= 0 &&
        ord < SCORING_EVENT_COUNT && n > 0) {
      rules[ord] = RibbonRule{n, sc, xp, cr};
      ++loaded;
    }
    line = next;
  }
  memcpy(g_ribbonRules, rules, sizeof(rules));
  Logf("ribbons: %d ribbon rules loaded for mode \"%s\"", loaded, m);
}

// Sends one ribbon (type-2 achievement) for event to the player owning pri.
static void SendRibbonAchievement(void *pri, uint32_t event) {
  if (event >= SCORING_EVENT_COUNT || g_ribbonRules[event].n <= 0)
    return;
  __try {
    uint8_t *p = (uint8_t *)pri;
    if (!IsReadable(p + OFF_PRI_SCORING_COMPONENT, 8) || !IsReadable(p + OFF_PRI_PRECAST_LOADOUT, 4))
      return;
    void *comp = *(void **)(p + OFF_PRI_SCORING_COMPONENT);
    if (!comp || !IsReadable(comp, 0x200))
      return;
    alignas(8) uint8_t ach[0x20] = {};
    ach[0] = 2;
    *(int32_t *)(ach + 0x04) = (int32_t)event;
    ach[0x08] = 1;
    *(int32_t *)(ach + 0x0C) = g_ribbonRules[event].score;
    *(int32_t *)(ach + 0x10) = g_ribbonRules[event].xp;
    *(int32_t *)(ach + 0x14) = g_ribbonRules[event].credits;
    *(int32_t *)(ach + 0x18) = *(int32_t *)(p + OFF_PRI_PRECAST_LOADOUT);
    ((void(__fastcall *)(void *, void *))(g_base + RVA_COMPONENT_ADD_RIBBON))(comp, ach);
    int net = ((int(__fastcall *)(void *))(g_base + RVA_COMPONENT_NET_CHECK))(comp);
    if (net == 1)
      ((void(__fastcall *)(void *, void *))(g_base + RVA_CLIENT_ADD_ACHIEVEMENT_RPC))(comp, ach);
    Logf("ribbons: event %u -> ribbon for player state %p (net %d%s)", event, pri, net,
         net == 1 ? ", sent" : ", not sent: not a remote owner");
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ribbons: EXCEPTION announcing event %u for %p", event, pri);
  }
}

// After a count went up: a ribbon when it reaches a multiple of the row's n.
static void MaybeAnnounceRibbon(void *pri, uint32_t event, unsigned count) {
  if (event < SCORING_EVENT_COUNT && count > 0 && g_ribbonRules[event].n > 0 &&
      count % (unsigned)g_ribbonRules[event].n == 0)
    SendRibbonAchievement(pri, event);
}

// The in-match ribbon popup. Added 2026-10-16.
//
// ClientAddAchievement (above) only files the ribbon into the client's
// scoring component list (the client's +0x350 is 0x4171E0 itself: type 2 ->
// 0x413740, no UI). The popup is a different RPC:
// AYPlayerReplicationInfo::ClientEventResult(FYEventResponse) -- sender stub
// 0x5E5280 (FName 0x3E101C8), client body 0x5AFEA0 (PRI vtable +0x698). The
// client takes the row's RIBBON name when m_ribbonAchieved (+0x04) is set,
// broadcasts it (0x5C59C0, isRibbon = that byte, points = eventScore +
// ribbonScore) to AYHUD::OnPlayerRepScoringEvent -> 0x494950 ->
// UYHUDWidget_ScoringEvents::BP_EventAddScoringEvent(text, level,
// isRibbonEvent, ribbonTexture), and plays "#Scoring_<name>".
//
// The host sends it already: PRI::ScoreEvent 0x5B30D0 fills the
// FYEventResponse (0x426DC0), calls AssignScoringReward (this hook) on it,
// then sends ClientEventResult if m_requiresHUDUpdate (+0x28) and the row's
// HUD flag (+0xB0) are set. It never sets the ribbon half. So, BEFORE the
// original runs, when this event completes a ribbon:
//   +0x04 m_ribbonAchieved = 1, +0x10 m_ribbonScore = the row's RibbonScore
//   (AssignScoringReward adds eventScore + ribbonScore to the score, as the
//   original server's did), +0x28 m_requiresHUDUpdate = 1 (0x426DC0 sets it
//   only for rows with an event score; GUESS: a ribbon also shows).
// Ribbon XP (+0x18) and credits (+0x20) stay 0: mmogbrain pays them from ev=.
// FYEventResponse (SDK): +0 m_id, +4 m_ribbonAchieved, +8 m_shipId,
// +0xC m_eventScore, +0x10 m_ribbonScore, +0x14 m_eventReward,
// +0x18 m_ribbonReward, +0x1C m_eventCredits, +0x20 m_ribbonCredits,
// +0x24 m_visibility, +0x28 m_requiresHUDUpdate.
// XP from scoring events per player, for the MVP. Not cleared when a player's
// result is sent (EventTotals is), so every result compares the same totals.
struct MatchXp {
  void *pri;
  int64_t xp;
};
static MatchXp g_matchXp[64] = {}; // under g_eventTotalsLock
static int64_t MatchXpOf(void *pri) {
  for (auto &m : g_matchXp)
    if (m.pri == pri)
      return m.xp;
  return 0;
}
static void __fastcall HookAssignScoringReward(void *pri, int32_t *reward) {
  bool tracked = false, ribbon = false;
  uint32_t event = SCORING_EVENT_COUNT;
  __try {
    if (pri && IsReadable(reward, 0x2C) && IsReadable((uint8_t *)pri + 0x148, 1) &&
        ((uint8_t *)pri)[0x148] == 3) {
      tracked = true;
      event = (uint32_t)reward[0] & 0xff; // m_id: the row's Id byte
      unsigned count = 0;
      AcquireSRWLockExclusive(&g_eventTotalsLock);
      EventTotals *slot = nullptr;
      for (auto &t : g_eventTotals) {
        if (t.pri == pri) { slot = &t; break; }
        if (!slot && !t.pri) slot = &t;
      }
      if (slot) {
        slot->pri = pri;
        if (event < SCORING_EVENT_COUNT && slot->counts[event] < 0xFFFF)
          count = ++slot->counts[event];
      }
      ReleaseSRWLockExclusive(&g_eventTotalsLock);
      ribbon = event < SCORING_EVENT_COUNT && count > 0 &&
               g_ribbonRules[event].n > 0 && count % (unsigned)g_ribbonRules[event].n == 0;
      if (ribbon) {
        ((uint8_t *)reward)[0x04] = 1;
        reward[4] = g_ribbonRules[event].score;
        ((uint8_t *)reward)[0x28] = 1;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    tracked = ribbon = false;
  }
  g_origAssignScoringReward(pri, reward);
  if (!tracked)
    return;
  __try {
    if (event <= SCORING_EVENT_CAPTAIN_KILL_LAST)
      OnCaptainKill(pri);
    int32_t xp = reward[5] + reward[6], cr = reward[7] + reward[8];
    if (xp > 0 || cr > 0) {
      AcquireSRWLockExclusive(&g_eventTotalsLock);
      for (auto &t : g_eventTotals)
        if (t.pri == pri) {
          t.xp += xp > 0 ? xp : 0;
          t.credits += cr > 0 ? cr : 0;
          t.events++;
          break;
        }
      for (auto &m : g_matchXp)
        if (m.pri == pri || !m.pri) {
          m.pri = pri;
          m.xp += xp > 0 ? xp : 0;
          break;
        }
      ReleaseSRWLockExclusive(&g_eventTotalsLock);
    }
    if (ribbon) {
      SendRibbonAchievement(pri, event);
      Logf("ribbons: event %u -> ribbon popup (ClientEventResult m_ribbonAchieved, ribbon score %d)",
             event, g_ribbonRules[event].score);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// One more occurrence of a scoring event for this player, for an event the
// host itself never fires here (see MVP / Man Of The Day below).
static void AddScoringEvent(void *pri, uint32_t event) {
  if (!pri || event >= SCORING_EVENT_COUNT)
    return;
  AcquireSRWLockExclusive(&g_eventTotalsLock);
  EventTotals *slot = nullptr;
  for (auto &t : g_eventTotals) {
    if (t.pri == pri) { slot = &t; break; }
    if (!slot && !t.pri) slot = &t;
  }
  unsigned count = 0;
  if (slot) {
    slot->pri = pri;
    if (slot->counts[event] < 0xFFFF)
      count = ++slot->counts[event];
  }
  ReleaseSRWLockExclusive(&g_eventTotalsLock);
  MaybeAnnounceRibbon(pri, event, count);
}

// The player's summed event XP and credits; false when the host awarded none
// (hook off, or an older mmogbrain without XP in its table).
static bool TakeEventTotals(void *pri, int64_t *xp, int64_t *credits, int *events,
                            char *ev = nullptr, size_t evSize = 0) {
  bool found = false;
  if (ev && evSize)
    ev[0] = 0;
  AcquireSRWLockExclusive(&g_eventTotalsLock);
  for (auto &t : g_eventTotals) {
    if (t.pri == pri) {
      *xp = t.xp; *credits = t.credits; *events = t.events;
      // "ordinal.count,..." for mmogbrain's ribbons (the "ev" parameter).
      size_t o = 0;
      for (int i = 0; ev && i < SCORING_EVENT_COUNT && o + 16 < evSize; ++i)
        if (t.counts[i])
          o += _snprintf_s(ev + o, evSize - o, _TRUNCATE, "%s%d.%u", o ? "," : "", i, (unsigned)t.counts[i]);
      auto &kept = g_takenEventCounts[g_takenEventNext++ % 64];
      kept.pri = pri;
      kept.at = GetTickCount();
      memcpy(kept.counts, t.counts, sizeof(kept.counts));
      t = EventTotals{};
      found = true;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_eventTotalsLock);
  return found;
}

// How often a scoring event fired for this player in the match that is ending:
// what is still being counted plus what went out with the result just now.
static int MatchEventCount(void *pri, int event) {
  int n = 0;
  DWORD now = GetTickCount();
  AcquireSRWLockExclusive(&g_eventTotalsLock);
  for (auto &t : g_eventTotals)
    if (t.pri == pri)
      n += t.counts[event];
  for (auto &k : g_takenEventCounts)
    if (k.pri == pri && now - k.at < 60000)
      n += k.counts[event];
  ReleaseSRWLockExclusive(&g_eventTotalsLock);
  return n;
}

static void TakeFairPlayChecks(const char *pid, uint8_t *pc, uint8_t *pri, char *path, size_t pathLen);

// The result is sent from a worker thread (2027-01-02). Until then the game
// thread waited for every answer, and two things went wrong, both verified from
// client_reports against the host logs of 12-31..01-02:
//   - an answer slower than the 2 s limit was dropped although mmogbrain had
//     paid it: no rewards were written, the client sent ShipXpError and its
//     rewards page stayed empty (11 of 4044 match ends, 11 of the 14 reports);
//   - with 5-10 players, each answer taking 0.2-1 s, the host ran at 8-9 updates
//     a second instead of 34 for 4-5 s, so the 3 s the rewards get to replicate
//     held few net updates (2 of the other 3 reports).
// One worker, so mmogbrain sees the results in the order the players finished.
// A result is idempotent per (match, player), so a request that got no answer
// is sent again: a mmogbrain restart no longer loses results.
#define RESULT_TRY_TIMEOUT_MS 10000 // one request
#define RESULT_RETRY_FOR_MS 60000   // from the match end
#define RESULT_JOBS 64
enum { RESULT_FREE = 0, RESULT_QUEUED = 1, RESULT_DONE = 2 };
struct ResultJob {
  volatile LONG state; // worker: QUEUED -> DONE; game thread: the others
  LONG seq;
  void *orbitComp;
  uint8_t *pc, *pri;
  bool tooLate; // the client's end-of-match flow started without the answer
  bool ok;
  int status, tries;
  DWORD queuedAt, tookMs;
  char pid[80], match[96], path[3584], body[8192];
  char summary[768]; // the log line up to "->"
};
static ResultJob g_resultJobs[RESULT_JOBS];
static HANDLE g_resultWake = nullptr;
static LONG g_resultSeq = 0;

static DWORD WINAPI ResultWorker(LPVOID) {
  static char buf[sizeof(ResultJob::body) + 1024];
  for (;;) {
    ResultJob *job = nullptr;
    for (auto &j : g_resultJobs)
      if (InterlockedCompareExchange(&j.state, 0, 0) == RESULT_QUEUED && (!job || j.seq < job->seq))
        job = &j;
    if (!job) {
      WaitForSingleObject(g_resultWake, INFINITE);
      continue;
    }
    for (;;) {
      const char *b = "";
      int n = 0;
      ++job->tries;
      job->ok = HttpGetLoopbackEx(job->path, buf, (int)sizeof(buf), &b, &n, RESULT_TRY_TIMEOUT_MS, &job->status);
      if (job->ok)
        strncpy_s(job->body, sizeof(job->body), b, _TRUNCATE);
      // 4xx is an answer; no answer and 5xx ("not recorded") are worth another try.
      bool again = !job->ok && (job->status == 0 || job->status >= 500);
      if (!again || GetTickCount() - job->queuedAt > RESULT_RETRY_FOR_MS)
        break;
      Sleep(1000);
    }
    job->tookMs = GetTickCount() - job->queuedAt;
    InterlockedExchange(&job->state, RESULT_DONE);
  }
}

// Game thread: a job to fill in, or null when all are taken or there is no
// worker. It is invisible to the worker until QueueResultJob.
static ResultJob *NewResultJob() {
  if (!g_resultWake) {
    HANDLE wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!wake)
      return nullptr;
    g_resultWake = wake;
    HANDLE th = CreateThread(nullptr, 0, ResultWorker, nullptr, 0, nullptr);
    if (!th) {
      g_resultWake = nullptr;
      CloseHandle(wake);
      return nullptr;
    }
    CloseHandle(th);
  }
  for (auto &j : g_resultJobs)
    if (InterlockedCompareExchange(&j.state, 0, 0) == RESULT_FREE)
      return &j;
  return nullptr;
}

static void QueueResultJob(ResultJob *j) {
  j->tooLate = j->ok = false;
  j->status = j->tries = 0;
  j->body[0] = 0;
  j->seq = ++g_resultSeq;
  j->queuedAt = GetTickCount();
  InterlockedExchange(&j->state, RESULT_QUEUED);
  SetEvent(g_resultWake);
}

// Game thread, with the answer (or without one): the rewards, then the log line.
static void FinishMatchResult(ResultJob *j) {
  if (j->ok && !j->tooLate && j->pri) {
    bool here = false;
    __try {
      here = IsReadable(j->pc, OFF_PC_ORBIT_COMPONENT + 8) &&
             *(void **)(j->pc + OFF_PC_ORBIT_COMPONENT) == j->orbitComp &&
             *(uint8_t **)(j->pc + OFF_PC_PLAYER_STATE) == j->pri && IsReadable(j->pri, OFF_PRI_TEAM + 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      here = false;
    }
    if (here)
      WriteEomRewards(j->pri, j->body, j->match);
    else
      Logf("eom rewards: %s left before the result's answer; paid, not shown", j->pid);
  } else if (j->ok && j->tooLate) {
    Logf("eom rewards: answer for %s came after its end-of-match flow started; paid, not shown", j->pid);
  }
  for (char *c = j->body; *c; ++c)
    if (*c == '\n') *c = ' ';
  Logf("%s -> %s%s", j->summary, j->ok ? "mmogbrain: " : "FAILED (mmogbrain unreachable or refused)", j->body);
  if (!j->ok || j->tries > 1 || j->tookMs > 2000)
    Logf("match result: %s answer after %lu ms, %d tries, HTTP %d", j->pid, j->tookMs, j->tries, j->status);
  if (j->ok)
    ClearFlownShips(j->pid);
}

// Queues the player's result; null when nothing was queued (no pid, no match).
static ResultJob *ReportMatchResult(void *orbitComp) {
  char pid[80], match[96], path[3584];
  uint8_t *priOut = nullptr, *pcOut = nullptr;
  int kills = 0, deaths = 0, assists = 0, team = 0, result = 0, score = 0;
  const char *teamSource = "none";
  float damage = 0, healing = 0;
  __try {
    uint8_t *pc = *(uint8_t **)((uint8_t *)orbitComp + OFF_COMPONENT_OWNER);
    if (!PlayerPIDForController(pc, pid, sizeof(pid))) {
      if (!RememberedControllerPID(pc, pid, sizeof(pid))) {
        Logf("match result: controller %p has no DNPID (connection URL unreadable "
             "and no loadout was served to it); not reported", pc);
        return nullptr;
      }
      Logf("match result: controller %p -- DNPID not readable from the connection "
           "at match end; using %s from its loadout", pc, pid);
    }
    uint8_t *pri = *(uint8_t **)(pc + OFF_PC_PLAYER_STATE);
    if (!IsReadable(pri, OFF_PRI_TEAM + 1)) {
      Logf("match result: %s has no player state; not reported", pid);
      return nullptr;
    }
    priOut = pri;
    pcOut = pc;
    kills = *(int32_t *)(pri + OFF_PRI_KILLS);
    deaths = *(int32_t *)(pri + OFF_PRI_DEATHS);
    assists = *(int32_t *)(pri + OFF_PRI_ASSISTS);
    damage = *(float *)(pri + OFF_PRI_DAMAGE_WEAPONS) +
             *(float *)(pri + OFF_PRI_DAMAGE_ABILITIES);
    score = *(int32_t *)(pri + OFF_PRI_SCORE);
    healing = *(float *)(pri + OFF_PRI_HEALING);
    team = pri[OFF_PRI_TEAM];
    teamSource = "PRI";
    if ((team < 1 || team > 2) && IsReadable(pc + OFF_PC_TEAM, 1)) {
      team = pc[OFF_PC_TEAM];
      teamSource = "controller";
    }
    uint8_t *gs = GameStateForPRI(pri);
    // One -MatchID per host process, but the process could play a second
    // round after a map travel; a new game state object is a new round, so
    // mmogbrain's (match, player) key does not swallow it.
    static uint8_t *s_lastGS = nullptr;
    if (gs && gs != s_lastGS) {
      s_lastGS = gs;
      ++s_round;
    }
    if (gs)
      result = gs[OFF_GS_FINAL_MATCH_RESULT];
    else
      Logf("match result: game state not found from PRI %p; reporting final=0", pri);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("match result: EXCEPTION reading the result for %p", orbitComp);
    return nullptr;
  }
  if (!MatchIDFromCommandLine(match, sizeof(match))) {
    Logf("match result: no -MatchID= on the command line; not reported");
    return nullptr;
  }
  if (s_round > 1) {
    size_t ml = strlen(match);
    _snprintf_s(match + ml, sizeof(match) - ml, _TRUNCATE, "-r%d", s_round);
  }
  if (!(damage >= 0 && damage < 1e9f))
    damage = 0;
  if (!(healing >= 0 && healing < 1e9f))
    healing = 0;
  if (score < 0 || score > 10000000)
    score = 0;
  // Loadout ids are FName text; escape anything a query string cannot carry.
  char ships[1024];
  size_t o = 0;
  for (const char *c = FlownShipsFor(pid); *c && o + 4 < sizeof(ships); ++c) {
    if (isalnum((unsigned char)*c) || strchr("-_.,", *c))
      ships[o++] = *c;
    else
      o += _snprintf_s(ships + o, sizeof(ships) - o, _TRUNCATE, "%%%02X", (unsigned char)*c);
  }
  ships[o] = 0;
  _snprintf_s(path, sizeof(path), _TRUNCATE,
              "/battle/result?match=%s&pid=%s&team=%d&final=%d&kills=%d&deaths=%d"
              "&assists=%d&damage=%d&ships=%s",
              match, pid, team, result, kills, deaths, assists, (int)damage, ships);
  // The original table's XP and credits the host awarded this player (see
  // HookAssignScoringReward). Absent when none were awarded: mmogbrain then
  // pays its formula, as before.
  // Match Finish: every player who finishes earns it (mmogbrain counts it per
  // result); announced here, at the player's end of match.
  if (priOut)
    SendRibbonAchievement(priOut, SCORING_EVENT_MATCH_END);
  // MVP: the most XP from scoring events among the players (see AddScoringEvent).
  if (priOut) {
    __try {
      uint8_t *gs = GameStateForPRI(priOut);
      if (gs && IsReadable(gs + 0x470, 16)) { // AGameState::PlayerArray (SDK)
        uint8_t **arr = *(uint8_t ***)(gs + 0x470);
        int count = *(int32_t *)(gs + 0x470 + 8);
        int64_t best = 0;
        void *mvp = nullptr; // the first of equals, as the game keeps it
        AcquireSRWLockExclusive(&g_eventTotalsLock);
        if (count > 0 && count <= 256 && IsReadable(arr, (size_t)count * 8))
          for (int i = 0; i < count; ++i)
            if (IsReadable(arr[i], sizeof(UObjectMin)) &&
                ClassChainContains((UObjectMin *)arr[i], "YPlayerReplicationInfo") && MatchXpOf(arr[i]) > best) {
              best = MatchXpOf(arr[i]);
              mvp = arr[i];
            }
        ReleaseSRWLockExclusive(&g_eventTotalsLock);
        if (mvp && mvp == priOut) {
          AddScoringEvent(priOut, SCORING_EVENT_MVP);
          Logf("ribbons: MVP -> %s (%lld event XP, the match's highest; score %d)", pid, (long long)best, score);
        }
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
  int64_t evXp = 0, evCr = 0;
  int evN = 0;
  char evCounts[SCORING_EVENT_COUNT * 10 + 8];
  if (priOut && TakeEventTotals(priOut, &evXp, &evCr, &evN, evCounts, sizeof(evCounts))) {
    size_t pl = strlen(path);
    // event_xp only when something paid XP or credits: its presence switches
    // mmogbrain from its formula to the table's figures.
    if (evN > 0)
      _snprintf_s(path + pl, sizeof(path) - pl, _TRUNCATE, "&event_xp=%lld&event_credits=%lld&events=%d",
                  (long long)evXp, (long long)evCr, evN);
    pl = strlen(path);
    if (evCounts[0])
      _snprintf_s(path + pl, sizeof(path) - pl, _TRUNCATE, "&ev=%s", evCounts);
  }
  // The kills by class, for mmogbrain's daily contracts (see RecordKill).
  char kl[KILL_LOG_MAX * 8 + 8];
  if (priOut && TakeKillLog(priOut, kl, sizeof(kl))) {
    size_t pl = strlen(path);
    _snprintf_s(path + pl, sizeof(path) - pl, _TRUNCATE, "&kl=%s", kl);
  }
  // Statistics screen: score, healing, seconds per ship class (ct= always
  // sent, empty when nothing was flown, so mmogbrain knows not to estimate).
  {
    char ct[CLASS_TIME_MAX * 16 + 8];
    ct[0] = 0;
    if (priOut)
      TakeClassTime(priOut, ct, sizeof(ct));
    size_t pl = strlen(path);
    _snprintf_s(path + pl, sizeof(path) - pl, _TRUNCATE, "&score=%d&heal=%d&ct=%s", score, (int)healing, ct);
  }
  // Fair-play checks: speed and damage counters (see TakeFairPlayChecks).
  if (priOut)
    TakeFairPlayChecks(pid, pcOut, priOut, path, sizeof(path));
  ResultJob *j = NewResultJob();
  if (!j) {
    Logf("match result: %s NOT reported, no free slot or worker", pid);
    return nullptr;
  }
  j->orbitComp = orbitComp;
  j->pc = pcOut;
  j->pri = priOut;
  strncpy_s(j->pid, sizeof(j->pid), pid, _TRUNCATE);
  strncpy_s(j->match, sizeof(j->match), match, _TRUNCATE);
  strncpy_s(j->path, sizeof(j->path), path, _TRUNCATE);
  _snprintf_s(j->summary, sizeof(j->summary), _TRUNCATE,
              "match result: %s team %d (%s) final %d kills %d deaths %d assists %d damage %d "
              "score %d healing %d event xp %lld credits %lld (%d events) ships [%s]",
              pid, team, teamSource, result, kills, deaths, assists, (int)damage, score, (int)healing,
              (long long)evXp, (long long)evCr, evN, FlownShipsFor(pid));
  QueueResultJob(j);
  return j;
}

// ---------------------------------------------------------------------------
// End-of-match rewards screen
//
// The screen was empty although mmogbrain pays: the client reads its rewards
// from two structures that only the missing server build ever filled and
// finalized. Its own log says "IsInEndOfMatchDataFinalized - Credits info /
// Match XP is NOT finalized therefore the server closed before EOM was
// finalized" (AYPlayerControllerBase 0x5BBD20), and the host's says the same.
// Verified from the exe's reflection data (2026-09-28):
//
//   PRI +0x800  m_creditsInfo  FYCreditsInfo (0x28):  +0x00 m_credits
//               TArray<int32> per EYCreditsPoolType (NOT EYXPPoolType: RankUp
//               0, Scoring 1, ...; mmogbrain sends that order since
//               2026-11-14), +0x10 m_finalized, +0x18
//               m_battleID FString. Checked at PRI+0x810.
//   PRI +0x930  -> the XP manager; +0xF8 m_matchXPInfo FYMatchXPInfo (0x38):
//               +0x00 m_freeXP TArray<int32> per pool, +0x10 m_shipsXP
//               TArray<YMatchShipXP>, +0x20 m_finalized (checked by 0x401DE0
//               at +0x118), +0x28 m_battleID.
//   YMatchShipXP (0x28): +0x00 ship id (int, what 0x3FB0D0 matches),
//               +0x08 m_shipXp TArray<int32>, +0x18 m_freeXp TArray<int32>.
//
// mmogbrain answers /battle/result with the payout split into those pools
// (credit_pools / xp_pools / ship_xp_pools, 13 each) and the fleet's ship ids,
// and this writes them in with the engine's own array/string assignment, then
// sets both finalized flags -- so the screen shows what was actually paid.
// Replication to the client is the engine's (both are replicated properties).
// Not verified live yet.
// ---------------------------------------------------------------------------

#define OFF_PRI_CREDITS_INFO 0x800
#define OFF_PRI_XP_MANAGER 0x930
#define OFF_XPM_MATCH_XP 0xF8
#define REWARD_POOLS 13
// A fleet can hold far more than 16 ships: 4 fleets on the server held 19 to
// 27 on 2026-11-16 (fleet positions up to 47). With a cap of 16 the ships
// past it got no XP entry, and the client's rewards screen reported "Free XP
// pools for heroship were not gathered correctly" / "Ship XP pools were not
// gathered correctly" for exactly those ship ids (client reports 2026-11-15
// and -16: a Legendary fleet of 19, mmogbrain sent 19 ids, the mod kept 16,
// the 3 reported ids were the 3 dropped). 64 x up to 10 digits fits v[1024].
#define MAX_FLEET_SHIPS 64
#define RVA_OPERATOR_NEW 0xE02DE0 // operator new(size) -> FMemory::Malloc

typedef void *(__fastcall *tOperatorNew)(size_t size);


#define RVA_ACTOR_FLUSH_NET_DORMANCY 0x171C000
#define VT_ACTOR_FORCE_NET_UPDATE 0x580
typedef void(__fastcall *tActorVoid)(void *actor);

// PushActorNow asks the engine to replicate an actor on its next net tick:
// FlushNetDormancy, then ForceNetUpdate. 1 if both calls were made.
static int PushActorNow(void *actor) {
  if (!actor)
    return 0;
  __try {
    ((tActorVoid)(g_base + RVA_ACTOR_FLUSH_NET_DORMANCY))(actor);
    void **vt = *(void ***)actor;
    ((tActorVoid)vt[VT_ACTOR_FORCE_NET_UPDATE / 8])(actor);
    return 1;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("eom rewards: EXCEPTION 0x%08X pushing actor %p", GetExceptionCode(), actor);
    return 0;
  }
}

// ---------------------------------------------------------------------------
// Rewards screen booster lines (added 2026-11-14)
//
// The client builds the screen's booster lines itself (UYEndOfMatchDataManager
// 0x345980 / 0x3456B0, GatherEomReward 0x340C40): a line (Win Bonus, First Win
// of the Day, Elite Status, Elite from Team, Battle Ready) is counted and
// labelled only when that booster's id is in PRI+0x7B8, and the Elite from
// Team percentage is multiplied by the number of names in PRI+0x790 (count at
// +0x798). Both are native PRI fields that only two client RPCs on the PRI
// write -- verified from their bodies, which the PRI vtable 0x2FD3C68 holds
// at the slots right after ClientSetTopPlayerMatchStats (0x6A8):
//
//   ClientSetActiveBoosterIDs(TArray<int32>)   slot 0x6B0, body 0x5B01F0:
//       add rcx, 0x7B8; jmp TArray<int32> assign 0x1CF3240
//   ClientSetEliteSharePlayers(TArray<FString>) slot 0x6B8, body 0x5B0230:
//       add rcx, 0x790; jmp TArray<FString> assign 0x21F560
//
// Nothing in this exe sends them (the server build did). mmogbrain answers
// /battle/result with booster_ids= (the boosters the result earned) and
// elite_share= (the elite allies' names, comma-separated; an empty entry
// still counts). Sent like ClientSetTopPlayerMatchStats: FindFunctionChecked
// on the PRI with the FName globals the static initialisers fill (0xCD9C6 /
// 0xCDA26: lea rcx -> 0x3E102B8 / 0x3E102D0, jmp FName ctor), then
// ProcessEvent. The parms are ours and read-only to the engine.
// ---------------------------------------------------------------------------
#define RVA_FNAME_CLIENT_SET_ACTIVE_BOOSTER_IDS 0x3E102B8
#define RVA_FNAME_CLIENT_SET_ELITE_SHARE_PLAYERS 0x3E102D0
#define MAX_BOOSTER_IDS 8
#define MAX_ELITE_SHARE 40

static void SendBoosterRPCs(uint8_t *pri, const char *body) {
  char v[640];
  int32_t ids[MAX_BOOSTER_IDS] = {};
  if (!FieldValue(body, "booster_ids", v, sizeof(v))) {
    Logf("eom boosters: mmogbrain sent no booster_ids (older mmogbrain?); booster lines stay hidden");
    return;
  }
  int nIds = v[0] ? ParseInts(v, ids, MAX_BOOSTER_IDS) : 0;

  static wchar_t names[MAX_ELITE_SHARE][48];
  static FStringMin share[MAX_ELITE_SHARE];
  int nShare = 0;
  if (FieldValue(body, "elite_share", v, sizeof(v)) && v[0]) {
    for (const char *c = v; c && nShare < MAX_ELITE_SHARE;) {
      const char *e = strchr(c, ',');
      int len = e ? (int)(e - c) : (int)strlen(c);
      char one[96];
      if (len >= (int)sizeof(one))
        len = (int)sizeof(one) - 1;
      memcpy(one, c, (size_t)len);
      one[len] = 0;
      int wl = MultiByteToWideChar(CP_UTF8, 0, one, -1, names[nShare], 48);
      if (wl <= 0) {
        names[nShare][0] = 0;
        wl = 1;
      }
      share[nShare] = {names[nShare], wl, wl};
      ++nShare;
      c = e ? e + 1 : nullptr;
    }
  }
  __try {
    tFindFunctionChecked find = (tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED);
    void **vt = *(void ***)pri;
    void *fn = find(pri, *(uint64_t *)(g_base + RVA_FNAME_CLIENT_SET_ACTIVE_BOOSTER_IDS));
    if (fn) {
      TArrayIntMin parms = {nIds ? ids : nullptr, nIds, nIds};
      ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(pri, fn, &parms);
    }
    void *fn2 = find(pri, *(uint64_t *)(g_base + RVA_FNAME_CLIENT_SET_ELITE_SHARE_PLAYERS));
    if (fn2) {
      struct {
        FStringMin *data;
        int32_t num, max;
      } parms2 = {nShare ? share : nullptr, nShare, nShare};
      ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(pri, fn2, &parms2);
    }
    Logf("eom boosters: PRI %p -- ClientSetActiveBoosterIDs %s (%d ids: %s), "
         "ClientSetEliteSharePlayers %s (%d elite allies)",
         pri, fn ? "sent" : "NOT FOUND", nIds, FieldValue(body, "booster_ids", v, sizeof(v)) ? v : "",
         fn2 ? "sent" : "NOT FOUND", nShare);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("eom boosters: EXCEPTION 0x%08X sending the booster RPCs for PRI %p", GetExceptionCode(), pri);
  }
}

// Hero ship lists (added 2026-11-24). mmogbrain sends, as
// "id:p0,...,p12;id:...", hero_ship_xp_pools (a flown hero's ship XP: its 70%)
// and hero_free_xp_pools (every earning hero's free XP: its 30% and the
// FreeXPFleetBonus pools 10/11). The client's rewards screen reads a hero's
// FREE list (GatherEomReward 0x340C40: a fleet ship whose id is a hero
// loadout, 0x547970, is shown from m_freeXp, and that list's total + pools 10
// and 11 go to the match's free XP), so all-zero lists showed the hero bonus
// as nothing. See mmogbrain hero_ship_bonus.go.
#define MAX_HERO_LISTS 16
struct HeroPools {
  int n;
  int32_t id[MAX_HERO_LISTS];
  int32_t pools[MAX_HERO_LISTS][REWARD_POOLS];
};

static void ParseHeroPools(const char *body, const char *key, HeroPools *out) {
  static char v[4096];
  out->n = 0;
  if (!FieldValue(body, key, v, sizeof(v)) || !v[0])
    return;
  for (char *c = v; c && *c && out->n < MAX_HERO_LISTS;) {
    char *next = strchr(c, ';');
    if (next)
      *next++ = 0;
    char *colon = strchr(c, ':');
    if (colon) {
      int i = out->n;
      out->id[i] = (int32_t)strtol(c, nullptr, 10);
      memset(out->pools[i], 0, sizeof(out->pools[i]));
      if (out->id[i] != 0 && ParseInts(colon + 1, out->pools[i], REWARD_POOLS) == REWARD_POOLS)
        out->n++;
    }
    c = next;
  }
}

static int32_t *HeroPoolsFor(HeroPools *h, int32_t id) {
  for (int i = 0; i < h->n; ++i)
    if (h->id[i] == id)
      return h->pools[i];
  return nullptr;
}

static void WriteEomRewards(uint8_t *pri, const char *body, const char *match) {
  char v[1024];
  int32_t credits[REWARD_POOLS] = {}, xp[REWARD_POOLS] = {}, shipXp[REWARD_POOLS] = {};
  int32_t zero[REWARD_POOLS] = {}, unplayed[REWARD_POOLS] = {};
  int32_t fleet[MAX_FLEET_SHIPS] = {}, flown[MAX_FLEET_SHIPS] = {};
  if (ParseInts(FieldValue(body, "credit_pools", v, sizeof(v)), credits, REWARD_POOLS) != REWARD_POOLS ||
      ParseInts(FieldValue(body, "xp_pools", v, sizeof(v)), xp, REWARD_POOLS) != REWARD_POOLS ||
      ParseInts(FieldValue(body, "ship_xp_pools", v, sizeof(v)), shipXp, REWARD_POOLS) != REWARD_POOLS) {
    Logf("eom rewards: mmogbrain sent no pools (older mmogbrain?); screen stays empty");
    return;
  }
  // What every fleet ship NOT flown earned (mmogbrain unplayedShipPools, 10% of
  // the XP without performance by default). Optional: an older mmogbrain does
  // not send it, and those ships then show 0, as before.
  bool haveUnplayed =
      ParseInts(FieldValue(body, "unplayed_ship_xp_pools", v, sizeof(v)), unplayed, REWARD_POOLS) == REWARD_POOLS;
  int nFleet = ParseInts(FieldValue(body, "fleet_ships", v, sizeof(v)), fleet, MAX_FLEET_SHIPS);
  if (nFleet == MAX_FLEET_SHIPS && strchr(v, ',')) {
    int listed = 1;
    for (const char *c = v; *c; ++c)
      listed += *c == ',';
    if (listed > MAX_FLEET_SHIPS)
      Logf("eom rewards: fleet of %d ships, only the first %d get an XP entry (MAX_FLEET_SHIPS); the client will "
           "report ShipXpError for the rest", listed, MAX_FLEET_SHIPS);
  }
  int nFlown = ParseInts(FieldValue(body, "flown_ships", v, sizeof(v)), flown, MAX_FLEET_SHIPS);
  static HeroPools heroShip, heroFree;
  ParseHeroPools(body, "hero_ship_xp_pools", &heroShip);
  ParseHeroPools(body, "hero_free_xp_pools", &heroFree);
  int heroShipWritten = 0, heroFreeWritten = 0;

  wchar_t wmatch[96];
  int ml = MultiByteToWideChar(CP_UTF8, 0, match, -1, wmatch, 96);
  FStringMin battleID = {wmatch, ml > 0 ? ml : 1, ml > 0 ? ml : 1};
  TArrayIntMin creditsArr = {credits, REWARD_POOLS, REWARD_POOLS};
  TArrayIntMin xpArr = {xp, REWARD_POOLS, REWARD_POOLS};
  TArrayIntMin shipArr = {shipXp, REWARD_POOLS, REWARD_POOLS};
  TArrayIntMin zeroArr = {zero, REWARD_POOLS, REWARD_POOLS};
  TArrayIntMin unplayedArr = {haveUnplayed ? unplayed : zero, REWARD_POOLS, REWARD_POOLS};
  tAssign fstr = (tAssign)(g_base + RVA_FSTRING_ASSIGN);
  tAssign tarr = (tAssign)(g_base + RVA_TARRAY_INT_ASSIGN);

  uint8_t *xpmOut = nullptr;
  __try {
    uint8_t *ci = pri + OFF_PRI_CREDITS_INFO;
    tarr(ci + 0x00, &creditsArr);
    ci[0x10] = 1;
    fstr(ci + 0x18, &battleID);

    uint8_t *xpm = *(uint8_t **)(pri + OFF_PRI_XP_MANAGER);
    xpmOut = xpm;
    if (!xpm || !IsReadable(xpm + OFF_XPM_MATCH_XP, 0x38)) {
      Logf("eom rewards: credits written; PRI %p has no XP manager, match XP not written", pri);
      return;
    }
    uint8_t *mx = xpm + OFF_XPM_MATCH_XP;
    tarr(mx + 0x00, &xpArr);
    uint8_t *ships = nullptr;
    if (nFleet > 0) {
      ships = (uint8_t *)((tOperatorNew)(g_base + RVA_OPERATOR_NEW))((size_t)nFleet * 0x28);
      if (!ships) {
        Logf("eom rewards: allocation failed; match XP not written");
        return;
      }
      memset(ships, 0, (size_t)nFleet * 0x28);
      for (int i = 0; i < nFleet; ++i) {
        uint8_t *e = ships + i * 0x28;
        *(int32_t *)e = fleet[i];
        bool wasFlown = false;
        for (int j = 0; j < nFlown; ++j)
          wasFlown |= flown[j] == fleet[i];
        int32_t *hs = HeroPoolsFor(&heroShip, fleet[i]), *hf = HeroPoolsFor(&heroFree, fleet[i]);
        TArrayIntMin heroShipArr = {hs, REWARD_POOLS, REWARD_POOLS};
        TArrayIntMin heroFreeArr = {hf, REWARD_POOLS, REWARD_POOLS};
        if (wasFlown && hs) {
          tarr(e + 0x08, &heroShipArr); // m_shipXp: a flown hero's 70%
          heroShipWritten++;
        } else {
          tarr(e + 0x08, wasFlown ? &shipArr : &unplayedArr); // m_shipXp
        }
        if (hf) {
          tarr(e + 0x18, &heroFreeArr); // m_freeXp: a hero's free XP and fleet bonus
          heroFreeWritten++;
        } else {
          tarr(e + 0x18, &zeroArr); // m_freeXp
        }
      }
    }
    // The previous (empty) array is not freed: it has nothing to free.
    TArrayIntMin *shipsXP = (TArrayIntMin *)(mx + 0x10);
    shipsXP->data = (int32_t *)ships;
    shipsXP->num = nFleet;
    shipsXP->max = nFleet;
    mx[0x20] = 1;
    fstr(mx + 0x28, &battleID);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("eom rewards: EXCEPTION 0x%08X writing PRI %p", GetExceptionCode(), pri);
    return;
  }
  // Push both actors to the owning client NOW rather than whenever the net
  // driver next considers them. The rewards are written straight into memory;
  // replication picks the change up only on the actor's next net update, and
  // with only the delay to rely on the client's end-of-match init stage still
  // found no pools in 4 of 5 matches (ShipXpError at 22:29, 23:59, 02:03,
  // 08:18 on 2026-09-29/30, each with the rewards written 4.5-5 s before the
  // transition, for exactly the reported ship ids). FlushNetDormancy first,
  // in case an actor is dormant (a dormant actor does not replicate at all).
  // Both are the engine's own AActor functions, from their native
  // registrations (0x1D3810A / 0x1D3812C): ForceNetUpdate's exec thunk
  // 0x1E70010 ends in "jmp [vtable+0x580]" (a virtual); FlushNetDormancy's
  // thunk 0x1E6FF00 jumps to its body 0x171C000 (this).
  //
  // ONLY the PRI. The XP manager (PRI+0x930) is a UYXPManager : UActorComponent,
  // NOT an actor (SDK: DreadGame.YXPManager), so FlushNetDormancy and vtable
  // +0x580 do not exist on it -- slot +0x580 of a component's vtable is some
  // other virtual. The first build of this pushed it too, and the client's
  // end-of-match screen lost its Rewards tab (MVP/Stats/Scoreboard only,
  // operator 2026-09-30). A component replicates through its owner's actor
  // channel, so forcing the PRI covers m_matchXPInfo as well.
  (void)xpmOut;
  SendBoosterRPCs(pri, body);
  int pushed = PushActorNow(pri);
  Logf("eom rewards: PRI %p written -- scoring pool credits %d xp %d, %d fleet ships "
       "(%d flown, unplayed share %d), hero lists ship %d/%d free %d/%d, both finalized; PRI pushed %d "
       "(FlushNetDormancy + ForceNetUpdate)",
       pri, credits[0], xp[0], nFleet, nFlown, haveUnplayed ? unplayed[0] : 0, heroShipWritten, heroShip.n,
       heroFreeWritten, heroFree.n, pushed);
}

// ---------------------------------------------------------------------------
// Teams, names and bot balance, from the game-mode timer
//
// Three gaps the host has because the original server build fed it match data:
//
//   Teams. The host never reads ?TEAM= (the only "TEAM=" in the exe is the
//   CLIENT's "TRAVEL %s?TEAM=%s"), and each human's PlayerState team
//   (AYPlayerReplicationInfo::m_team +0x940) stayed YT_NONE 0 -- so players
//   were missing from the scoreboard, results scored them as no team, and two
//   TDM players shared a side.
//
//   Names. Every join arrives with an empty ?Name= (the client's Browse
//   replaces it with its empty nickname), so AGameMode::InitNewPlayer named
//   players 257, 258. The name comes from mmogbrain by DNPID
//   (GET /battle/player), else the join URL's PlayerName=.
//
//   Bots. In the proving ground the bot targets are the mode's fixed team size
//   (gm+0x97C, copied to gm+0x980 / +0x984 by 0x3678F0); nothing subtracts the
//   humans, so three players still got 8 bots on their side. The game's own
//   SetTeamSizeAI (body 0x381550: sets the target, then 0x381FA0 trims surplus
//   bots) is called with teamSize - humans.
//
// CHANGED 2026-09-28: the first version did the team and name at PostLogin
// through the ProcessEvent hook, calling AYPlayerController::SetTeam. With it,
// only the LAST player to join got his own loadout (the others' ship picks
// never reached FindLoadoutByID -- host logs 01:07 and 01:09); with it off
// (DN_HOST_NO_TEAM_SYNC=1, 01:24) both players' fits registered. So this runs
// from the once-a-second game-mode timer instead, writes only the team bytes
// that are wrong (the controller already had the right team in the proving
// ground), and calls no SetTeam. NOT verified live yet.
#define OFF_GS_PLAYER_ARRAY 0x470 // AGameState::PlayerArray (SDK)
#define OFF_ACTOR_OWNER 0xC8      // AActor::Owner (SDK)
#define OFF_GM_TEAM_SIZE 0x97C
#ifndef OFF_GM_AI_TARGET_T1
#define OFF_GM_AI_TARGET_T1 0x980
#endif
#define RVA_SET_TEAM_SIZE_AI 0x381550

typedef void(__fastcall *tSetTeamSizeAI)(void *gameMode, int team, int size);
static bool SwitchOn(const char *envName, const char *markerFile);

struct PlayerSeen {
  void *pc;
  bool named;
  int lastTeamFix;
  int lastTeamCheck;  // pawn*100 + controller*10 + player state team of the last logged mismatch
  int teamCheckLines; // "team check" lines logged for this controller (capped)
  char fleet[33];   // the match fleet's id (/battle/player fleet=), "" = none
  DWORD fleetSince; // GetTickCount() when it was learned
  int fleetSends;   // ClientSetActiveFleetId sends so far
  int lastClass;    // class index (0-4, ShipClassIndex) of the last ship seen; -1 none
};
static PlayerSeen g_seen[128];

static PlayerSeen *SeenFor(void *pc) {
  PlayerSeen *freeSlot = nullptr;
  for (auto &p : g_seen) {
    if (p.pc == pc)
      return &p;
    if (!freeSlot && !p.pc)
      freeSlot = &p;
  }
  if (freeSlot) {
    freeSlot->pc = pc;
    freeSlot->named = false;
    freeSlot->lastTeamFix = -1;
    freeSlot->lastTeamCheck = -1;
    freeSlot->teamCheckLines = 0;
    freeSlot->fleet[0] = 0;
    freeSlot->fleetSince = 0;
    freeSlot->fleetSends = 0;
    freeSlot->lastClass = -1;
  }
  return freeSlot;
}

// Captain appearance. AYPlayerReplicationInfo::m_captainDisplayInformation is
// a replicated FString with RepNotify at +0x758 (SDK DreadGame_Classes.h: Net,
// Transient, RepNotify). On a client OnRep_CaptainData builds the captain from
// it ("GENDER_x;#iiS=..#iiH=.."). The login-less host never fills it, so every
// client drew the other players with the default captain. The string is the
// player's saved one from mmogbrain (/battle/player captain=), data the
// original server had. From PR #80 (they resolved the offset by reflection).
// NOT verified live: that clients re-render the captain from the OnRep alone.
#define OFF_PRI_CAPTAIN_DISPLAY 0x758
static void SetCaptainDisplayInfo(uint8_t *pc, const char *body) {
  char v[512];
  if (!FieldValue(body, "captain", v, sizeof(v)) || !v[0] || strlen(v) >= sizeof(v) - 1)
    return;
  uint8_t *pri = IsReadable(pc + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) : nullptr;
  if (!pri || !IsReadable(pri + OFF_PRI_CAPTAIN_DISPLAY, sizeof(FStringMin))) {
    Logf("captain: no player state on controller %p", pc);
    return;
  }
  static wchar_t w[512];
  int wl = MultiByteToWideChar(CP_UTF8, 0, v, -1, w, 512);
  if (wl <= 1)
    return;
  FStringMin tmp = {w, wl, wl};
  ((tAssign)(g_base + RVA_FSTRING_ASSIGN))(pri + OFF_PRI_CAPTAIN_DISPLAY, &tmp);
  Logf("captain: player state %p +0x%x = \"%s\"", pri, OFF_PRI_CAPTAIN_DISPLAY, v);
}

// ---------------------------------------------------------------------------
// The match fleet -> the client (ClientSetActiveFleetId), added 2026-11-11
//
// A client shows and spawns the ships of its ACTIVE fleet, and the original
// battle server told it which fleet that is for the match:
// AYPlayerControllerBase::OnFleetInitializationComplete (0x5BCDC0-0x5BCE4E,
// authority only) sends the client RPC ClientSetActiveFleetId(FName) (sender
// 0x5E5B40-0x5E5B7D: FindFunctionChecked(PC, FName global 0x3E102C0), then
// ProcessEvent with the FName as the only parameter) with the active fleet of
// the server's fleet manager. This host's fleet managers never initialise for
// a remote player (no login), so the RPC was never sent and each client
// fielded whatever fleet was selected in its hangar: a squad member without
// the squad's fleet type played on another fleet, and a player who changed
// fleet while queued picked ships of the wrong tiers (first seen 2026-11-11,
// mmogbrain's 403 for the pick).
//
// mmogbrain names the fleet (/battle/player "fleet=": the FID the client was
// sent for its fleet of the match's fleet type), and the mod sends the RPC.
// The parameter is FName(<FID text>, FNAME_Add): the client keys its fleets
// by exactly that (0x2A1D450).
//
// Sent three times (at join, +5 s, +20 s): the client's body (0x5B0200-
// 0x5B0224) is a silent no-op while the controller has no fleet manager
// (PC+0x958), and the client creates that in InitDataManager (0x5BA4D0-
// 0x5BA5CE) only once its PlayerState has replicated -- a different actor
// channel than the RPC's. The store itself (0x35AAD0) is a plain write, so a
// repeat changes nothing.
//
// NOT verified live: that the ship selection follows the RPC (its readers
// take the active fleet on demand through 0x345420, e.g. 0x4EB990, 0x41E2A0;
// the selection widget itself is a Blueprint).
#define RVA_FNAME_CLIENT_SET_ACTIVE_FLEET_ID 0x3E102C0
static const DWORD kFleetSendAfterMs[] = {0, 5000, 20000};
static const int kFleetSends = (int)(sizeof(kFleetSendAfterMs) / sizeof(kFleetSendAfterMs[0]));

static void SendActiveFleet(uint8_t *pc, PlayerSeen *seen) {
  if (!seen->fleet[0] || seen->fleetSends >= kFleetSends ||
      GetTickCount() - seen->fleetSince < kFleetSendAfterMs[seen->fleetSends])
    return;
  int send = ++seen->fleetSends;
  __try {
    wchar_t text[33];
    for (int i = 0; i < 33; ++i)
      text[i] = (wchar_t)seen->fleet[i];
    FNameMin id = {};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&id, text, 1 /* FNAME_Add */);
    uint64_t name = *(uint64_t *)(g_base + RVA_FNAME_CLIENT_SET_ACTIVE_FLEET_ID);
    void *fn = name ? ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(pc, name) : nullptr;
    if (!fn) {
      Logf("fleet: ClientSetActiveFleetId not found on controller %p; not sent", pc);
      seen->fleetSends = kFleetSends;
      return;
    }
    uint64_t parms = *(uint64_t *)&id; // the one parameter: FName fleetId
    void **vt = *(void ***)pc;
    ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(pc, fn, &parms);
    Logf("fleet: ClientSetActiveFleetId(%s) sent to controller %p, send %d/%d",
         seen->fleet, pc, send, kFleetSends);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("fleet: EXCEPTION sending ClientSetActiveFleetId to controller %p", pc);
    seen->fleetSends = kFleetSends;
  }
}

// The fleet= line of /battle/player: 32 hex characters, or nothing is sent.
static void RememberMatchFleet(uint8_t *pc, PlayerSeen *seen, const char *pid, const char *body) {
  char v[64];
  if (!FieldValue(body, "fleet", v, sizeof(v)) || !v[0]) {
    Logf("fleet: mmogbrain named no match fleet for controller %p (pid %s); "
         "ClientSetActiveFleetId not sent", pc, pid);
    return;
  }
  size_t n = strlen(v);
  bool hex = n == 32;
  for (size_t i = 0; hex && i < n; ++i)
    hex = isxdigit((unsigned char)v[i]) != 0;
  if (!hex) {
    Logf("fleet: mmogbrain's fleet id \"%s\" for controller %p is not 32 hex characters; not sent", v, pc);
    return;
  }
  memcpy(seen->fleet, v, 33);
  seen->fleetSince = GetTickCount();
  seen->fleetSends = 0;
  Logf("fleet: controller %p (pid %s) fields fleet %s in this match", pc, pid, v);
}

// Player reputation (rank icons). AYPlayerReplicationInfo +0x938 is the
// UYReputationManager (0x1405B5860 reads it: base int at +0x108, eight pool
// ints through the TArray at +0x110/+0x118). +0x108 is m_initialReputation,
// replicated with RepNotify (OnRep_Reputation). Every machine builds the
// manager for every player in UYReputationManager's init (0x3FE2F0 ->
// 0x4055B0): off a login-less host it takes the machine's OWN mmog reputation
// (YA_PlayerGet "rep", mmog+0x3914), and a host that never writes the field
// leaves it at the class default 0, which is not replicated. So on every client
// every in-match rank came out as the viewer's own (verified in 32 uploaded
// client logs: exactly one rank per log in the scoreboard-icon failures). The
// rank lists read it through the client's ladder: the HUD teammate list
// (0x4CAB20), the scoreboard (YUIScoreBoardData::Create 0x4DF810), the
// end-of-match scoreboard and captain labels (0x44ABB0, 0x4DF480) and the
// loadout tooltip (0x436390). mmogbrain sends rep= in /battle/player (the
// player's reputation, never 0); this writes it. NOT verified live: that the
// value replicates and the clients' OnRep keeps it (theory from the client's
// own init code).
#define OFF_PRI_REPUTATION_MANAGER 0x938
#define OFF_REPMGR_INITIAL_REPUTATION 0x108
static void SetPlayerReputation(uint8_t *pc, const char *pid, const char *body) {
  char v[32];
  if (!FieldValue(body, "rep", v, sizeof(v)) || !v[0])
    return; // an older mmogbrain: leave the clients' own value alone
  long rep = strtol(v, nullptr, 10);
  if (rep < 1)
    return;
  __try {
    uint8_t *pri = IsReadable(pc + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) : nullptr;
    uint8_t *mgr = pri && IsReadable(pri + OFF_PRI_REPUTATION_MANAGER, 8)
                       ? *(uint8_t **)(pri + OFF_PRI_REPUTATION_MANAGER) : nullptr;
    if (!mgr || !IsReadable(mgr, OFF_REPMGR_INITIAL_REPUTATION + 4)) {
      Logf("reputation: controller %p (pid %s) has no player state / reputation manager yet (%p / %p)",
           pc, pid, pri, mgr);
      return;
    }
    int before = *(int32_t *)(mgr + OFF_REPMGR_INITIAL_REPUTATION);
    *(int32_t *)(mgr + OFF_REPMGR_INITIAL_REPUTATION) = (int32_t)rep;
    Logf("reputation: controller %p (pid %s) player state %p manager %p +0x%x %d -> %ld",
         pc, pid, pri, mgr, OFF_REPMGR_INITIAL_REPUTATION, before, rep);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("reputation: controller %p (pid %s) -- exception writing the reputation", pc, pid);
  }
}

// Membership (2026-12-09). The host lets in anyone who connects, and a client
// holding a stale YA_Connect joins whatever host now listens on that port: a
// Legendary TDM squad member was sent to his finished match's port 7903, the
// port went to a Veteran Turbo TDM formed 16 s later, and he played that one
// (mmogbrain battle_member.go; the stale push itself is fixed there). So
// /battle/player says member=0 for a player the server never put into this
// match (match = this host's -MatchID), and the host closes that player's
// connection: the client shows "host closed the connection" and goes back to
// the hangar, as when a host shuts down. No member= line (an unknown match,
// an older mmogbrain) or no answer at all lets the player in.
//
// UNetConnection::Close 0x1A57E30 (.pdata 0x1A57E30-0x1A57E60, cold chunk
// 0x1A57E60-0x1A57F1F), found by its own log line "UNetConnection::Close: %s,
// Channels: %i, Time: %s" that every host log carries; (this) only. It closes
// the control channel, sets the connection's state to closed (+0x124 = 1) and
// flushes; the net driver then logs the player out on its next tick. No vtable
// holds it (vtslot.py), so it is called directly, as the engine does.
//
// Off-switch dn_host_no_member_kick.txt / DN_HOST_NO_MEMBER_KICK=1 (turning
// players away is the riskiest kind of change): the verdict is then only logged.
#define RVA_NETCONN_CLOSE 0x1A57E30
typedef void(__fastcall *tNetConnClose)(void *conn);
static bool TurnAwayNonMember(uint8_t *pc, const char *pid, const char *match, const char *body) {
  char v[8];
  if (!FieldValue(body, "member", v, sizeof(v)) || strcmp(v, "0") != 0)
    return false;
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_MEMBER_KICK", "dn_host_no_member_kick.txt") ? 0 : 1;
  if (!s_on) {
    Logf("membership: controller %p (pid %s) is not in match %s -- let in (dn_host_no_member_kick)", pc, pid,
         match);
    return false;
  }
  __try {
    if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8))
      return false;
    uint8_t *conn = *(uint8_t **)(pc + OFF_PC_NETCONNECTION);
    if (!conn || !IsReadable(conn, 0x128))
      return false;
    Logf("membership: controller %p (pid %s) is not in match %s (a stale address) -- closing its connection %p",
         pc, pid, match, conn);
    ((tNetConnClose)(g_base + RVA_NETCONN_CLOSE))(conn);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("membership: EXCEPTION 0x%08X closing the connection of controller %p", GetExceptionCode(), pc);
    return false;
  }
}

static void NamePlayer(uint8_t *gm, uint8_t *pc, PlayerSeen *seen) {
  seen->named = true; // one attempt per player, logged either way
  static wchar_t name[64];
  name[0] = 0;
  const char *source = "mmogbrain";
  char pid[80], path[288], body[1024], v[128], match[96];
  match[0] = 0;
  if (PlayerPIDForController(pc, pid, sizeof(pid))) {
    // match= (the host's -MatchID) is for the fleet= line; without it
    // mmogbrain takes the player's running match.
    if (MatchIDFromCommandLine(match, sizeof(match)))
      _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/player?pid=%s&match=%s", pid, match);
    else
      _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/player?pid=%s", pid);
    if (HttpGetLoopback(path, body, sizeof(body))) {
      if (TurnAwayNonMember(pc, pid, match, body))
        return;
      if (FieldValue(body, "name", v, sizeof(v)) && v[0])
        MultiByteToWideChar(CP_UTF8, 0, v, -1, name, 32);
      SetCaptainDisplayInfo(pc, body);
      SetPlayerReputation(pc, pid, body);
      RememberMatchFleet(pc, seen, pid, body);
    } else {
      Logf("fleet: no /battle/player answer for controller %p (pid %s, HTTP %d); "
           "ClientSetActiveFleetId not sent", pc, pid, g_httpLastStatus);
    }
  }
  if (!name[0]) {
    source = "join URL";
    if (!UrlOptionWideForController(pc, L"PlayerName=", name, 32)) {
      Logf("names: no name for controller %p (pid %s): mmogbrain had none and "
           "the join URL has no PlayerName", pc, pid[0] ? pid : "<none>");
      return;
    }
  }
  static uint64_t s_changeName = 0;
  if (!s_changeName) {
    FNameMin n = {};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, L"ChangeName", 1 /* FNAME_Add */);
    s_changeName = *(uint64_t *)&n;
  }
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(gm, s_changeName);
  if (!fn) {
    Logf("names: ChangeName not found on game mode %p", gm);
    return;
  }
  // AGameMode_ChangeName_Params (SDK): Controller +0x00, FString +0x08,
  // bool bNameChange +0x18.
  struct {
    void *controller;
    FStringMin newName;
    uint8_t bNameChange;
    uint8_t pad[7];
  } parms = {};
  parms.controller = pc;
  int len = (int)wcslen(name);
  parms.newName = {name, len + 1, len + 1};
  void **vt = *(void ***)gm;
  ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(gm, fn, &parms);
  char narrow[64];
  WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), nullptr, nullptr);
  Logf("names: controller %p is now \"%s\" (from %s)", pc, narrow, source);
}

static void FixTeam(uint8_t *pc, uint8_t *pri, PlayerSeen *seen) {
  char v[8];
  if (!UrlOptionForController(pc, L"TEAM=", v, sizeof(v)))
    return;
  int want = atoi(v);
  if (want < 1 || want > 2)
    return;
  int priTeam = pri[OFF_PRI_TEAM];
  int pcTeam = IsReadable(pc + OFF_PC_TEAM, 1) ? pc[OFF_PC_TEAM] : want;
  if (priTeam == want && pcTeam == want)
    return;
  pri[OFF_PRI_TEAM] = (uint8_t)want;
  if (IsReadable(pc + OFF_PC_TEAM, 1))
    pc[OFF_PC_TEAM] = (uint8_t)want;
  if (seen->lastTeamFix != want) // do not repeat the line every second
    Logf("team sync: controller %p TEAM=%d -- player state %d -> %d, controller %d -> %d",
         pc, want, priTeam, want, pcTeam, want);
  seen->lastTeamFix = want;
}

// Native team assignment at login (2026-11-18).
//
// The host's own game mode InitNewPlayer (0x373520, .pdata 0x373520-0x373573
// plus its continuation; vtable slot 0x850 of every multiplayer game mode)
// parses the join URL's options TEAM (ANSI "TEAM" at 0x2E87424), CLASS and
// LOADOUT, then calls vtable +0x9C0 = SetTeamFromName
// (0x381270, .pdata 0x381270-0x38152A, 698 bytes, no direct callers; same
// slot in the TDM/TER/... vtables 0x2E95618, 0x2E99D88, 0x2E9B108, 0x2E9D2D0,
// 0x2E9FBE8, 0x2EA06D8, 0x305C288; the vtable 0x2E987E0 overrides it with
// 0x381530, which always picks team 1) as (gameMode, playerController,
// FString *teamOption): rcx = game mode, rdx = controller, r8 = FString
// {data, int num incl. terminator at +8}. It compares the string,
// case-insensitively, with "TEAM1" / "TEAM2" / "TEAM3" and calls
// AYPlayerController::SetTeam (0x5961F0: PC +0xC30, then the player state).
// Our YA_Connect sends the bare number, the client formats it verbatim into
// "TRAVEL <Connect>?TEAM=<Team>", and "2" is none of those strings, so the
// game never assigned a team natively and every human sat on the controller
// default (team 1) until FixTeam (above, 1 Hz) wrote the right one -- up to a
// second after the login, long enough for a pawn to be possessed and the
// client's Territory HUD to cache the wrong local team (+0x390 at SetYPawn).
//
// This gives the game the string it expects before any pawn exists. The
// original is called with "TEAMn" for "1"/"2"/"3" and with the untouched
// string for anything else; the client and mmogbrain are not touched, and
// FixTeam stays as the backstop. Hooks the body (an ordinary method, not an
// exec thunk), so no FFrame is involved.
// NOT verified live: needs a real join (the headless smoke has no players).
#define RVA_GM_SET_TEAM_FROM_NAME 0x381270
typedef void(__fastcall *tSetTeamFromName)(void *gm, void *pc, FStringMin *name);
static tSetTeamFromName g_origSetTeamFromName = nullptr;

static void __fastcall HookSetTeamFromName(void *gm, void *pc, FStringMin *name) {
  wchar_t buf[8] = {};
  FStringMin alt = {};
  FStringMin *use = name;
  int want = 0;
  char other[16] = {};
  __try {
    if (name && name->data && name->num >= 2 && IsReadable(name->data, sizeof(wchar_t) * (name->num < 16 ? name->num : 16))) {
      if (name->num == 2 && name->data[1] == 0 && name->data[0] >= L'1' && name->data[0] <= L'3') {
        want = name->data[0] - L'0';
        buf[0] = L'T'; buf[1] = L'E'; buf[2] = L'A'; buf[3] = L'M';
        buf[4] = (wchar_t)(L'0' + want);
        alt.data = buf;
        alt.num = alt.max = 6; // "TEAMn" + terminator
        use = &alt;
      } else {
        // Not a bare number: the game's own compare decides. Keep a short
        // printable copy for the log (a few lines at most, below).
        int n = 0;
        for (; n < 15 && n < name->num - 1; ++n)
          other[n] = (name->data[n] >= 32 && name->data[n] < 127) ? (char)name->data[n] : '?';
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    use = name;
    want = 0;
  }
  g_origSetTeamFromName(gm, pc, use);
  g_joiningController = pc;
  __try {
    uint8_t *c = (uint8_t *)pc;
    uint8_t *pri = (c && IsReadable(c + OFF_PC_PLAYER_STATE, 8)) ? *(uint8_t **)(c + OFF_PC_PLAYER_STATE) : nullptr;
    int pcTeam = (c && IsReadable(c + OFF_PC_TEAM, 1)) ? c[OFF_PC_TEAM] : -1;
    int priTeam = pri && IsReadable(pri + OFF_PRI_TEAM, 1) ? pri[OFF_PRI_TEAM] : -1;
    if (want) {
      Logf("team option: controller %p joined with TEAM=%d -> \"TEAM%d\"; controller team now %d, player state %d",
           pc, want, want, pcTeam, priTeam);
    } else if (other[0]) {
      static int s_otherLines = 0; // a client cannot flood the log through its URL
      if (s_otherLines < 8) {
        ++s_otherLines;
        Logf("team option: controller %p joined with TEAM=%s -> passed through unchanged; controller team now %d, player state %d",
             pc, other, pcTeam, priTeam);
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// ?DNTeamSize=<n> from the host's command line (dn-dedicated adds it for a
// team size set on mmogbrain's admin dashboard): each side is filled with
// bots up to n, humans included. 0 = not set, keep the host's own size.
static int HostTeamSizeOverride() {
  static int s_size = -1;
  if (s_size >= 0)
    return s_size;
  s_size = 0;
  const wchar_t *cmd = GetCommandLineW();
  const wchar_t *p = cmd ? wcsstr(cmd, L"DNTeamSize=") : nullptr;
  if (p) {
    int n = _wtoi(p + 11);
    if (n >= 1 && n <= 60)
      s_size = n;
    Logf("team size: DNTeamSize=%d on the command line -> %d per side%s", n, s_size,
         s_size ? "" : " (out of range 1..60, ignored)");
  }
  return s_size;
}

// ?DNTeamAI=<t1><t2> (2026-11-18): a custom room's "Fill With AI" per team,
// passed by dn-dedicated ("10" = team 1 gets bots, team 2 none). A side whose
// digit is 0 is kept at no bots by the balance below (with DNTeamSize, which
// custom rooms always send). Absent or malformed: both sides get bots, as
// before. Returns whether team (1 or 2) may have bots.
static bool HostTeamAI(int team) {
  static int s_ai[2] = {-1, -1};
  if (s_ai[0] < 0) {
    s_ai[0] = s_ai[1] = 1;
    const wchar_t *cmd = GetCommandLineW();
    const wchar_t *p = cmd ? wcsstr(cmd, L"DNTeamAI=") : nullptr;
    if (p) {
      wchar_t a = p[9], b = a ? p[10] : 0;
      if ((a == L'0' || a == L'1') && (b == L'0' || b == L'1')) {
        s_ai[0] = a == L'1';
        s_ai[1] = b == L'1';
        Logf("team ai: DNTeamAI on the command line -> team 1 bots %s, team 2 bots %s",
             s_ai[0] ? "yes" : "no", s_ai[1] ? "yes" : "no");
      } else {
        Logf("team ai: DNTeamAI on the command line is not two 0/1 digits; ignored (bots on both sides)");
      }
    }
  }
  return team == 1 ? s_ai[0] != 0 : team == 2 ? s_ai[1] != 0 : true;
}

// Bot census (2026-11-07): how many bots each side CAN have and has. The
// team fill (0x381FA0, verified in the exe) walks the mode's bot list
// (gm+0x968, count gm+0x970, 0x38 bytes an entry, team byte at +8) and lets
// each entry hold at most one bot (its slot gm+0x9A0[i], a weak pointer;
// count gm+0x9A8), spawning it (0x3671C0) while the team's live count is
// under the target (gm+0x980 / +0x984). So a side never has more bots than
// its entries in the list, whatever DNTeamSize asks. Logged when the
// numbers change, at most every 30 s.
#define OFF_GM_NPC_LIST 0x968
#define OFF_GM_NPC_SLOTS 0x9A0
#define NPC_ENTRY_SIZE 0x38
static void BotCensusTick(uint8_t *gm) {
  static void *s_gm = nullptr;
  static DWORD s_last = 0;
  static int s_prev[6] = {-1, -1, -1, -1, -1, -1};
  DWORD now = GetTickCount();
  if (s_gm == gm && now - s_last < 30000)
    return;
  int count = *(int32_t *)(gm + OFF_GM_NPC_COUNT);
  uint8_t *list = *(uint8_t **)(gm + OFF_GM_NPC_LIST);
  uint8_t *slots = *(uint8_t **)(gm + OFF_GM_NPC_SLOTS);
  int nSlots = *(int32_t *)(gm + OFF_GM_NPC_SLOTS + 8);
  if (count <= 0 || count > 512 || !IsReadable(list, (size_t)count * NPC_ENTRY_SIZE))
    return;
  int entries[3] = {0, 0, 0}, alive[3] = {0, 0, 0};
  for (int i = 0; i < count; ++i) {
    int team = list[(size_t)i * NPC_ENTRY_SIZE + 8];
    if (team != 1 && team != 2)
      continue;
    ++entries[team];
    if (slots && i < nSlots && nSlots <= 512 && IsReadable(slots + (size_t)i * 8, 8) &&
        ((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(slots + (size_t)i * 8))
      ++alive[team];
  }
  int cur[6] = {entries[1], entries[2], alive[1], alive[2], *(int32_t *)(gm + OFF_GM_AI_TARGET_T1),
                *(int32_t *)(gm + OFF_GM_AI_TARGET_T1 + 4)};
  if (s_gm == gm && memcmp(cur, s_prev, sizeof cur) == 0)
    return;
  s_gm = gm;
  s_last = now;
  memcpy(s_prev, cur, sizeof cur);
  Logf("bot census: list T1 %d T2 %d entries; alive T1 %d T2 %d; targets T1 %d T2 %d; team size %d; "
       "max spawns per class in a team %d",
       cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], *(int32_t *)(gm + OFF_GM_TEAM_SIZE),
       *(int32_t *)(gm + 0x988));
}

// Bot list extension for DNTeamSize (2026-11-07). A side can have at most as
// many bots as it has entries in m_npcPlayers (see the census above): the
// Highlands TDM list has 24 a side, so a team size of 40 stopped at 24 bots.
// When the team size is larger, the list is extended once per game mode,
// before the pre-match fill, with copies of that side's own entries
// (FYTrainingMatchAI, 0x38 bytes, SDK: m_TMNpcName FName +0x00, m_team +0x08,
// m_npcSpawnIDs TArray<FName> +0x10, m_aiFleetType +0x20, m_characterPreset
// +0x28). The spawn-ID array is engine-owned memory, so each copy gets its
// own (FMemory), the same way the engine copies the struct. The bot slots
// (gm+0x9A0) need nothing: 0x3671C0 appends a slot for every entry past the
// end of the slot array (verified in the exe). UNTESTED in a match: copies
// share their originals' spawn points.
#define OFF_GM_NPC_MAX 0x974
#define OFF_GM_MAX_SPAWNS_PER_CLASS 0x988 // m_maxSpawnsPerClassInATeam (SDK)
#define NPC_LIST_LIMIT 512
#define NPC_FLEET_TYPES 8 // EYFleetType values seen as a byte; Recruit/Veteran/Legendary in use
typedef void(__fastcall *tFMemFreeBots)(void *p);
#define RVA_FMEMORY_FREE_BOTS 0xBFC9C0 // FMemory::Free, the same as RVA_FMEMORY_FREE
static void ExtendBotList(uint8_t *gm, int size) {
  static void *s_done = nullptr;
  if (s_done == gm || size <= 0)
    return;
  s_done = gm;
  int n = *(int32_t *)(gm + OFF_GM_NPC_COUNT);
  uint8_t *list = *(uint8_t **)(gm + OFF_GM_NPC_LIST);
  if (n <= 0 || n > NPC_LIST_LIMIT || !IsReadable(list, (size_t)n * NPC_ENTRY_SIZE))
    return;
  // Grouped by side AND fleet type (m_aiFleetType +0x20): the game keeps
  // only the entries of the match's fleet type before it fills (a 40-a-side
  // list of mixed copies came out at 13 a side, 2026-11-07 16:09), so each
  // fleet type of each side gets `size` entries. Highlands TDM: 24 a side.
  int per[3][NPC_FLEET_TYPES] = {};
  for (int i = 0; i < n; ++i) {
    uint8_t *e = list + (size_t)i * NPC_ENTRY_SIZE;
    int team = e[8], fleet = e[0x20];
    if ((team == 1 || team == 2) && fleet < NPC_FLEET_TYPES)
      ++per[team][fleet];
  }
  int add[3][NPC_FLEET_TYPES] = {};
  int extra = 0;
  char groups[256];
  int gl = 0;
  groups[0] = 0;
  for (int team = 1; team <= 2; ++team)
    for (int f = 0; f < NPC_FLEET_TYPES; ++f) {
      if (!per[team][f])
        continue;
      add[team][f] = size > per[team][f] ? size - per[team][f] : 0;
      extra += add[team][f];
      if (gl < (int)sizeof groups - 32)
        gl += _snprintf_s(groups + gl, sizeof groups - gl, _TRUNCATE, " T%d/fleet %d: %d -> %d;", team, f, per[team][f],
                          per[team][f] + add[team][f]);
    }
  if (!extra) {
    Logf("bot list: every side and fleet type already has team size %d or more:%s", size, groups);
    return;
  }
  if (n + extra > NPC_LIST_LIMIT) {
    Logf("bot list: %d entries + %d would pass %d; not extended:%s", n, extra, NPC_LIST_LIMIT, groups);
    return;
  }
  int total = n + extra;
  uint8_t *nb = (uint8_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))((size_t)total * NPC_ENTRY_SIZE, 0);
  if (!nb) {
    Logf("bot list: allocation of %d entries failed; not extended", total);
    return;
  }
  memcpy(nb, list, (size_t)n * NPC_ENTRY_SIZE);
  int k = n;
  for (int team = 1; team <= 2; ++team)
    for (int f = 0; f < NPC_FLEET_TYPES; ++f)
      for (int j = 0, need = add[team][f]; need > 0; j = (j + 1) % n) {
        uint8_t *src = list + (size_t)j * NPC_ENTRY_SIZE;
        if (src[8] != team || src[0x20] != f)
          continue;
        uint8_t *dst = nb + (size_t)k * NPC_ENTRY_SIZE;
        memcpy(dst, src, NPC_ENTRY_SIZE);
        // m_npcSpawnIDs: its own buffer.
        uint8_t *ids = *(uint8_t **)(src + 0x10);
        int idn = *(int32_t *)(src + 0x18);
        uint8_t *copy = nullptr;
        if (ids && idn > 0 && idn < 1024 && IsReadable(ids, (size_t)idn * 8)) {
          copy = (uint8_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))((size_t)idn * 8, 0);
          if (copy)
            memcpy(copy, ids, (size_t)idn * 8);
        }
        *(uint8_t **)(dst + 0x10) = copy;
        *(int32_t *)(dst + 0x18) = copy ? idn : 0;
        *(int32_t *)(dst + 0x1C) = copy ? idn : 0;
        ++k;
        --need;
      }
  *(uint8_t **)(gm + OFF_GM_NPC_LIST) = nb;
  *(int32_t *)(gm + OFF_GM_NPC_COUNT) = total;
  *(int32_t *)(gm + OFF_GM_NPC_MAX) = total;
  ((tFMemFreeBots)(g_base + RVA_FMEMORY_FREE_BOTS))(list);
  Logf("bot list: extended for team size %d, %d -> %d entries (copies of the map's own):%s max spawns per class in a team %d",
       size, n, total, groups, *(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS));
}

// ---------------------------------------------------------------------------
// The bot ship left behind in orbit (2026-12-26)
//
// Player report 2026-12-25: an NPC ship far outside the map for a whole TDM
// match. In 119 of 209 TDM matches the first bot stayed in the orbit area
// (z about -430,000), and in all 114 where its team was cut within a second
// of its spawn. Read in the exe:
//   - The fill (0x381FA0, from 0x3678F0) gives every bot list entry up to the
//     target a player state (slot gm+0x9A0[i]); 0x3678F0 sets both targets to
//     the full team size, players not subtracted.
//   - The game mode's timer then queues ONE ship a second in the scene manager
//     (0x3822F0 -> 0x374550; the queue place goes to gm+0x990[i]). The ship
//     itself spawns later, in the scene manager's own tick (0x2693A0).
//   - The balance below ran in the same tick, right after that. Its trim
//     (0x36AC10) takes the team's first live entry, finds no ship to blow up,
//     removes the player state -- and the queued ship spawns all the same.
//   - The drop from orbit (0x3836F0) walks the slots, so that ship stays.
// A trim between the first spawn and the drop (a player joining late) also
// leaves ships behind (host logs: 27 of 52 such matches, against 787 of
// 2,063). THEORY for why: the trim's damage does nothing before the match.
// So: the fill gets the right number at once (HookFillBotTeams), and the
// balance waits while a trim would leave a ship behind (BotTrimMustWait).
#define RVA_FILL_BOT_TEAMS 0x381FA0  // .pdata 0x381FA0, chained to 0x3822C1
#define OFF_GM_NPC_SCENE_INDEX 0x990 // TArray<int32>: scene manager entry per bot list entry, -1 = none yet
#define OFF_SCENE_NPC_SPAWNED 0x88   // byte in the scene entry: 0 = queued, ship not spawned (0x2693A0, 0x259650)
typedef void(__fastcall *tFillBotTeams)(void *gm, uint8_t notify);
static tFillBotTeams g_origFillBotTeams = nullptr;
static void *g_botsSetUp = nullptr; // the game mode whose bots 0x3678F0 has set up

// Bots a side should have: its size less the humans on it.
static int WantedBots(int size, int team, int humans) {
  int want = size - humans;
  return want < 0 || !HostTeamAI(team) ? 0 : want; // !HostTeamAI: a custom room side without AI fill
}

static bool BotMatchRunning(uint8_t *gm) {
  uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
  return gs && IsReadable(gs + OFF_GS_MATCH_RUNNING, 1) && gs[OFF_GS_MATCH_RUNNING];
}

// Live bots of a team (list entries whose slot holds a player state), and how
// many of them have a ship queued that has not spawned yet.
static int LiveBots(uint8_t *gm, int team, int *queued) {
  *queued = 0;
  int count = *(int32_t *)(gm + OFF_GM_NPC_COUNT);
  uint8_t *list = *(uint8_t **)(gm + OFF_GM_NPC_LIST);
  uint8_t *slots = *(uint8_t **)(gm + OFF_GM_NPC_SLOTS);
  int nSlots = *(int32_t *)(gm + OFF_GM_NPC_SLOTS + 8);
  if (count <= 0 || count > NPC_LIST_LIMIT || nSlots <= 0 || nSlots > NPC_LIST_LIMIT ||
      !IsReadable(list, (size_t)count * NPC_ENTRY_SIZE) || !IsReadable(slots, (size_t)nSlots * 8))
    return 0;
  int32_t *idx = *(int32_t **)(gm + OFF_GM_NPC_SCENE_INDEX);
  int nIdx = *(int32_t *)(gm + OFF_GM_NPC_SCENE_INDEX + 8);
  if (nIdx <= 0 || nIdx > NPC_LIST_LIMIT || !IsReadable(idx, (size_t)nIdx * 4))
    nIdx = 0;
  uint8_t *sm = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  uint8_t *scene = nullptr;
  int nScene = 0;
  if (sm && IsReadable(sm + OFF_SCENE_NPCS, 16)) {
    scene = *(uint8_t **)(sm + OFF_SCENE_NPCS);
    nScene = *(int32_t *)(sm + OFF_SCENE_NPCS_COUNT);
    if (nScene <= 0 || nScene > 4096 || !IsReadable(scene, (size_t)nScene * NPC_SPAWN_SIZE))
      nScene = 0;
  }
  int live = 0;
  for (int i = 0; i < count && i < nSlots; ++i) {
    if (list[(size_t)i * NPC_ENTRY_SIZE + 8] != team ||
        !((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(slots + (size_t)i * 8))
      continue;
    ++live;
    if (i < nIdx && idx[i] >= 0 && idx[i] < nScene &&
        !scene[(size_t)idx[i] * NPC_SPAWN_SIZE + OFF_SCENE_NPC_SPAWNED])
      ++*queued;
  }
  return live;
}

// True while cutting a team to `want` bots would leave a ship behind: before
// the match runs (the ships are in orbit), or for a moment while one of the
// team's ships is queued. The second wait is capped at 10 s, so a ship that
// never spawns cannot keep a surplus bot for good.
static bool BotTrimMustWait(uint8_t *gm, int team, int want) {
  static void *s_gm = nullptr;
  static DWORD s_since[3];
  static bool s_told[3];
  if (s_gm != gm) {
    s_gm = gm;
    memset(s_since, 0, sizeof s_since);
    memset(s_told, 0, sizeof s_told);
  }
  int queued = 0;
  int live = LiveBots(gm, team, &queued);
  if (live <= want) { // nothing to cut
    s_since[team] = 0;
    return false;
  }
  if (!BotMatchRunning(gm)) {
    if (!s_told[team]) {
      s_told[team] = true;
      Logf("bot balance: team %d has %d bots and needs %d; the surplus goes when the match starts, not in orbit", team,
           live, want);
    }
    return true;
  }
  if (!queued) {
    s_since[team] = 0;
    return false;
  }
  DWORD now = GetTickCount();
  if (!s_since[team])
    s_since[team] = now ? now : 1;
  return now - s_since[team] < 10000;
}

// Before the game fills the teams: targets of size - humans instead of the
// full size, so no bot is made only to be cut a moment later. It only lowers a
// target, and never below the bots the team has, so it never causes a trim;
// the balance's own calls arrive with the right target and pass unchanged.
static void __fastcall HookFillBotTeams(void *gameMode, uint8_t notify) {
  uint8_t *gm = (uint8_t *)gameMode;
  __try {
    if (IsReadable(gm + OFF_GM_ENABLE_SPAWN_AI, 1) && gm[OFF_GM_ENABLE_SPAWN_AI] && IsReadable(gm + OFF_GM_GAMESTATE, 8)) {
      uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
      uint8_t **arr = nullptr;
      int count = 0;
      if (gs && IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16)) {
        arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
        count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
        if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
          count = 0;
      }
      int humans[3] = {0, 0, 0};
      for (int i = 0; i < count; ++i) {
        uint8_t *pri = arr[i];
        if (!IsReadable(pri, OFF_PRI_TEAM + 1))
          continue;
        uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
        if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
            !*(void **)(pc + OFF_PC_NETCONNECTION))
          continue;
        int t = pri[OFF_PRI_TEAM];
        if (t == 1 || t == 2)
          ++humans[t];
      }
      int size = *(int32_t *)(gm + OFF_GM_TEAM_SIZE);
      int forced = HostTeamSizeOverride();
      for (int team = 1; team <= 2 && size > 0; ++team) {
        int32_t *target = (int32_t *)(gm + OFF_GM_AI_TARGET_T1 + (team - 1) * 4);
        if (*target <= 0)
          continue;
        g_botsSetUp = gm;
        if (forced <= 0 && !humans[team]) // the balance's old rule: only sides with humans
          continue;
        int queued = 0;
        int want = WantedBots(size, team, humans[team]), live = LiveBots(gm, team, &queued);
        if (want < live)
          want = live;
        if (*target > want) {
          Logf("bot fill: %d human(s) on team %d; team size %d -> filling %d bots, not %d", humans[team], team, size, want,
               *target);
          *target = want;
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot fill: EXCEPTION 0x%08X before the fill", GetExceptionCode());
  }
  g_origFillBotTeams(gameMode, notify);
}

static void PruneDeparted(uint8_t **arr, int count);

// Runs once a second on the game thread (HookGameModeTimer).
static void PlayersTick(uint8_t *gm) {
  __try {
    if (!IsReadable(gm + OFF_GM_GAMESTATE, 8))
      return;
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
      return;
    uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
    int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
    if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
      return;
    PruneDeparted(arr, count);
    int humans = 0;
    int humansOnTeam[3] = {0, 0, 0};
    int humanClasses[3][5] = {};
    for (int i = 0; i < count; ++i) {
      uint8_t *pri = arr[i];
      if (!IsReadable(pri, OFF_PRI_TEAM + 1))
        continue;
      uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
      // Humans only: a player controller with a network connection -- not the
      // host's own local player, not a bot's AI controller.
      if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) ||
          !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
          !*(void **)(pc + OFF_PC_NETCONNECTION))
        continue;
      ++humans;
      PlayerSeen *seen = SeenFor(pc);
      if (!seen)
        continue;
      FixTeam(pc, pri, seen);
      // Diagnostic (2026-11-18, for the Conquest minimap friend/enemy report):
      // a human's ship team (pawn +0x8C0, replicated; the client colours its
      // minimap markers from it and caches the local team from it at
      // SetYPawn) must equal the controller's (+0xC30) and the player
      // state's (+0x940). One line per distinct combination, at most 8 per
      // controller; a recovery re-arms it.
      if (IsReadable(pc + OFF_CONTROLLER_PAWN, 8)) {
        uint8_t *pawn = *(uint8_t **)(pc + OFF_CONTROLLER_PAWN);
        if (pawn && IsReadable(pawn + OFF_SHIP_TEAM, 1) && IsReadable(pc + OFF_PC_TEAM, 1)) {
          int st = pawn[OFF_SHIP_TEAM], pt = pc[OFF_PC_TEAM], rt = pri[OFF_PRI_TEAM];
          if (st == pt && st == rt) {
            seen->lastTeamCheck = -1;
          } else if (seen->lastTeamCheck != st * 100 + pt * 10 + rt && seen->teamCheckLines < 8) {
            seen->lastTeamCheck = st * 100 + pt * 10 + rt;
            ++seen->teamCheckLines;
            Logf("team check: %p ship team %d controller %d player state %d DIFFER", pc, st, pt, rt);
          }
        }
      }
      int t = pri[OFF_PRI_TEAM];
      if (t == 1 || t == 2)
        ++humansOnTeam[t];
      // The class each human flies, or flew last (dead, in orbit), for the
      // bots' counter choice (BotClassChoice).
      if (IsReadable(pc + OFF_CONTROLLER_PAWN, 8)) {
        uint8_t *pawn = *(uint8_t **)(pc + OFF_CONTROLLER_PAWN);
        if (pawn && IsReadable(pawn + OFF_PAWN_SHIP_CLASS, 1)) {
          int ci = ShipClassIndex(pawn[OFF_PAWN_SHIP_CLASS]);
          if (ci >= 0)
            seen->lastClass = ci;
        }
      }
      if ((t == 1 || t == 2) && seen->lastClass >= 0)
        ++humanClasses[t][seen->lastClass];
      if (!seen->named)
        NamePlayer(gm, pc, seen);
      SendActiveFleet(pc, seen);
    }

    memcpy(g_humanClasses, humanClasses, sizeof g_humanClasses);

    // Humans take bot slots on their own team, in any mode with bots
    // (m_enableSpawnAI set): proving ground (all humans on team 1) and PvP.
    //
    // With ?DNTeamSize=<n> (a team size set on mmogbrain's admin dashboard,
    // 2026-11-07) the host's own team size is replaced by it -- written to
    // gm+0x97C, which 0x3678F0 copies into the bot targets at setup -- and
    // BOTH sides are kept at n - humans every second, also a side with no
    // humans, and also after a side's target fell to 0 (humans filled it),
    // so bots come back when players leave. Without it, the host's size and
    // the old rule (only sides with humans) stay as they were.
    if (IsReadable(gm + OFF_GM_ENABLE_SPAWN_AI, 1) && gm[OFF_GM_ENABLE_SPAWN_AI]) {
      int forced = HostTeamSizeOverride();
      if (forced > 0 && *(int32_t *)(gm + OFF_GM_TEAM_SIZE) != forced) {
        Logf("team size: host %d -> %d per side (DNTeamSize from mmogbrain)", *(int32_t *)(gm + OFF_GM_TEAM_SIZE), forced);
        *(int32_t *)(gm + OFF_GM_TEAM_SIZE) = forced;
      }
      if (forced > 0) {
        ExtendBotList(gm, forced);
        // m_maxSpawnsPerClassInATeam (+0x988, SDK) is 2 in every mode's data:
        // the game's own team balance. GetRandSpawnForNPC (0x371B50, traced
        // 2026-12-14) counts the five classes on the bot's team, players
        // included, and spawns only classes under this cap. Raised only as
        // far as the team size needs -- five classes, so ceil(size / 5): 8 ->
        // 2, 20 -> 4, 40 -> 8. Until 2026-12-14 it was raised to the team
        // size itself (8), which switched the balance off: a side could get
        // three or more ships of one class (9 of 38 spawns in the first two
        // measured TDM matches). Every bot list entry already holds its side's
        // whole ship set (smoke host, Highlands TDM: 48 entries, ~27 spawn
        // IDs each), so the cap alone decides.
        int perClass = (forced + 4) / 5;
        if (*(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS) > 0 &&
            *(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS) < perClass) {
          Logf("team size: max spawns per class in a team %d -> %d (team size %d over 5 classes)",
               *(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS), perClass, forced);
          *(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS) = perClass;
        }
      }
      BotCensusTick(gm);
      int size = *(int32_t *)(gm + OFF_GM_TEAM_SIZE);
      for (int team = 1; team <= 2; ++team) {
        int target = *(int32_t *)(gm + OFF_GM_AI_TARGET_T1 + (team - 1) * 4); // +0x980, +0x984
        if (target > 0)
          g_botsSetUp = gm;
        int want = WantedBots(size, team, humansOnTeam[team]);
        // Bots set up (0x3678F0 ran; before that a call would fill early).
        // The old rule reads that from target > 0, which a full side loses.
        bool adjust = forced > 0 ? g_botsSetUp == gm : target > 0 && humansOnTeam[team] > 0;
        if (size > 0 && adjust && target != want && !BotTrimMustWait(gm, team, want)) {
          ((tSetTeamSizeAI)(g_base + RVA_SET_TEAM_SIZE_AI))(gm, team, want);
          Logf("bot balance: %d human(s) on team %d; team size %d -> team %d bots %d -> %d",
               humansOnTeam[team], team, size, team, target, want);
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("players tick: EXCEPTION on game mode %p", gm);
  }
}

// Seconds per ship class (see AddClassTime). Runs from the same once-a-second
// game-mode timer, timed by the tick count rather than assumed to be 1 s.
static void ClassTimeTick(uint8_t *gm) {
  static DWORD s_last = 0;
  static void *s_lastGM = nullptr;
  DWORD now = GetTickCount();
  DWORD elapsed = (s_lastGM == gm && s_last) ? now - s_last : 0;
  s_last = now;
  s_lastGM = gm;
  if (!elapsed)
    return;
  __try {
    if (!IsReadable(gm + OFF_GM_GAMESTATE, 8))
      return;
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
      return;
    uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
    int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
    if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
      return;
    for (int i = 0; i < count; ++i) {
      uint8_t *pri = arr[i];
      if (!IsReadable(pri, OFF_PRI_TEAM + 1))
        continue;
      uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
      if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) ||
          !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
          !*(void **)(pc + OFF_PC_NETCONNECTION) || !IsReadable(pc + OFF_CONTROLLER_PAWN, 8))
        continue;
      uint8_t *pawn = *(uint8_t **)(pc + OFF_CONTROLLER_PAWN);
      if (pawn && IsReadable(pawn + OFF_PAWN_SHIP_CLASS, 1)) {
        AddClassTime(pri, pawn[OFF_PAWN_SHIP_CLASS], elapsed);
        NoteShipClass(pri, pawn[OFF_PAWN_SHIP_CLASS]);
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// ---------------------------------------------------------------------------
// Fair-play checks: ship speed and damage counters (on; added 2026-11-05)
//
// Operator 2026-11-05, after a player was called a hacker: "add a speed check
// ... and a damage received check, maybe the server has some damage counters
// wrong". Nothing here acts on a player: it measures, logs, and reports the
// figures with the match result (mmogbrain stores them per match).
//
// Speed. The host simulates every ship from its inputs (see "Player ship
// physics"), so what it measures is what the match actually saw. Once a
// second (HookGameModeTimer) every human's ship and every bot's ship (the
// combat scene manager's NPC list, as NpcAiStartTick reads it) is sampled:
// the distance its root component moved since the last sample over the time
// between them. A single second faster than SPEED_JUMP_UPS is a JUMP (respawn,
// the orbit teleport, a warp ability) and counted apart; otherwise the
// sustained speed is the lowest of three consecutive samples, so one fast
// second never counts. Ships have no top-speed field (UYVehicleMovementComp
// moves them by forces: m_throttleForces / m_dragForces), so the bots flying
// the same EYShipClass in the same match are reported beside the human for
// scale. Scale, from the Conquest speed diagnostic (host logs 2026-10-29): AI
// ships average 20-500 units/s over 30 s.
//
// What is FLAGGED, changed 2026-11-09. The first rules -- sustained above
// 1.5 x the class's bots (20+ bot samples) or above 2000 units/s -- flagged
// 267 of ~830 results in four days (32%): humans sustain up to 2999 units/s
// in classes whose bots never pass 1410 (mobility abilities the bots do not
// fly with; corvettes 2921 vs 1007), so neither rule separates anything.
// Both figures are still reported; the flag is now the JUMP count: seconds
// faster than SPEED_JUMP_UPS. A hacked ship moving faster than that moves
// so every second, while the legitimate causes (respawn, orbit teleport,
// warp) gave at most 69 in a match (the median match had 0). GUESS: the
// SPEED_FLAG_JUMPS threshold; it is a measurement, not proof.
//
// Damage. Every hit goes through YPawn::TakeDamage (0x59BAF0, hooked for the
// command ship gun log; float damage, FDamageEvent&, instigating controller,
// causer -> damage dealt). Per human controller it sums what the player dealt
// (instigator = the player's controller, victim not the player's own ship)
// and what the player's ship received, the amount asked and the amount
// dealt. At the match result these are set against the player state's own
// counters, the ones that are reported: m_totalDamageDealtWithWeapons +0x908
// + WithAbilities +0x90C, m_totalDamageReceived +0x910, m_rawDamageReceivedTotal
// +0x918 (SDK dump DreadGame_Classes.h AYPlayerReplicationInfo). GUESS:
// counters "disagree" outside 0.8-1.25x once either side passes 10000.
//
// First live match (2026-11-05 21:04-21:15, two players): dealt matched to
// within 2 of ~490000 and ~375000 -- the reported damage is right. Received
// did NOT match and is not meant to: m_totalDamageReceived was 0.76x and
// 0.65x of the TakeDamage sum, m_rawDamageReceivedTotal 1.9x and 2.2x (more
// than was even asked), so they count something else (THEORY: shield hits
// are left out of m_totalDamageReceived; m_totalDamageReceivedOnShield +0x920
// is logged to test it). Only dealt is flagged since; received is reported
// for the record.
#define SPEED_JUMP_UPS 3000.0f
#define SPEED_FLAG_JUMPS 120 // seconds faster than SPEED_JUMP_UPS in one match
#define CHECK_SLOTS 128
#define CHECK_CLASSES 21 // EYShipClass 0..20

struct SpeedClassStat {
  int samples;     // valid (non-jump) one-second samples
  float max1;      // fastest single second
  float max3;      // fastest sustained (lowest of three in a row)
};
struct HumanCheck {
  void *pc;
  SpeedClassStat cls[CHECK_CLASSES];
  int jumps;
  float maxJump;   // largest one-second displacement counted as a jump
  // damage, from TakeDamage
  int hitsDealt, hitsTaken;
  double dealt, dealtAsked, dealtToHumans;
  double taken, takenAsked, takenNoInstigator;
};
static HumanCheck g_humanChecks[CHECK_SLOTS] = {};
static SpeedClassStat g_botSpeed[CHECK_CLASSES] = {};
static void *g_checksGM = nullptr;
static SRWLOCK g_checksLock = SRWLOCK_INIT;

static HumanCheck *HumanCheckFor(void *pc, bool create) {
  HumanCheck *freeSlot = nullptr;
  for (auto &h : g_humanChecks) {
    if (h.pc == pc)
      return &h;
    if (!freeSlot && !h.pc)
      freeSlot = &h;
  }
  if (create && freeSlot) {
    *freeSlot = HumanCheck{};
    freeSlot->pc = pc;
    return freeSlot;
  }
  return nullptr;
}

static bool IsHumanController(void *ctrl) {
  return ctrl && IsReadable((uint8_t *)ctrl + OFF_PC_NETCONNECTION, 8) &&
         ClassChainContains((UObjectMin *)ctrl, "PlayerController") &&
         *(void **)((uint8_t *)ctrl + OFF_PC_NETCONNECTION);
}

// From HookPawnTakeDamage, for every hit.
static void DamageCheckHit(void *victimPawn, float asked, float dealt, void *instigator) {
  if (!(asked >= 0 && asked < 1e7f) || !(dealt >= -1e7f && dealt < 1e7f))
    return;
  __try {
    void *victimCtrl = IsReadable((uint8_t *)victimPawn + OFF_PAWN_CONTROLLER, 8)
                           ? *(void **)((uint8_t *)victimPawn + OFF_PAWN_CONTROLLER) : nullptr;
    bool victimHuman = IsHumanController(victimCtrl);
    bool shooterHuman = instigator && instigator != victimCtrl && IsHumanController(instigator);
    if (!victimHuman && !shooterHuman)
      return;
    AcquireSRWLockExclusive(&g_checksLock);
    if (shooterHuman)
      if (HumanCheck *h = HumanCheckFor(instigator, true)) {
        h->hitsDealt++;
        h->dealt += dealt;
        h->dealtAsked += asked;
        if (victimHuman)
          h->dealtToHumans += dealt;
      }
    if (victimHuman)
      if (HumanCheck *h = HumanCheckFor(victimCtrl, true)) {
        h->hitsTaken++;
        h->taken += dealt;
        h->takenAsked += asked;
        if (!instigator)
          h->takenNoInstigator += dealt;
      }
    ReleaseSRWLockExclusive(&g_checksLock);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// One ship's last samples, by pawn (a new ship starts a new chain).
struct SpeedTrack {
  void *pawn;
  void *pc;          // the human's controller; nullptr for a bot
  float pos[3];
  DWORD at;
  float prev[2];     // the two samples before this one (0 = none)
  bool seen;
};
static SpeedTrack g_speedTracks[160] = {};

static void AddSpeedSample(SpeedClassStat &s, float v, const float prev[2]) {
  s.samples++;
  if (v > s.max1)
    s.max1 = v;
  if (prev[0] > 0 && prev[1] > 0) {
    float sustained = v < prev[0] ? v : prev[0];
    if (prev[1] < sustained)
      sustained = prev[1];
    if (sustained > s.max3)
      s.max3 = sustained;
  }
}

static void SampleShip(void *pawn, void *pc, DWORD now) {
  float pos[3];
  if (!pawn || !ActorLocation(pawn, pos) || !IsReadable((uint8_t *)pawn + OFF_PAWN_SHIP_CLASS, 1))
    return;
  int cls = ((uint8_t *)pawn)[OFF_PAWN_SHIP_CLASS];
  SpeedTrack *t = nullptr, *freeT = nullptr;
  for (auto &x : g_speedTracks) {
    if (x.pawn == pawn) { t = &x; break; }
    if (!freeT && !x.pawn) freeT = &x;
  }
  if (!t) {
    if (!freeT)
      return;
    t = freeT;
    *t = SpeedTrack{};
    t->pawn = pawn;
    t->pc = pc;
    memcpy(t->pos, pos, sizeof(pos));
    t->at = now;
    t->seen = true;
    return;
  }
  t->seen = true;
  DWORD dt = now - t->at;
  float dx = pos[0] - t->pos[0], dy = pos[1] - t->pos[1], dz = pos[2] - t->pos[2];
  float dist = sqrtf(dx * dx + dy * dy + dz * dz);
  memcpy(t->pos, pos, sizeof(pos));
  t->at = now;
  if (dt < 500 || dt > 2500 || cls <= 0 || cls >= CHECK_CLASSES) {
    t->prev[0] = t->prev[1] = 0;
    return;
  }
  float v = dist * 1000.0f / (float)dt;
  if (!(v >= 0 && v < 1e7f))
    return;
  AcquireSRWLockExclusive(&g_checksLock);
  if (v > SPEED_JUMP_UPS) {
    if (pc)
      if (HumanCheck *h = HumanCheckFor(pc, true)) {
        h->jumps++;
        if (dist > h->maxJump)
          h->maxJump = dist;
      }
    t->prev[0] = t->prev[1] = 0;
  } else {
    if (pc) {
      if (HumanCheck *h = HumanCheckFor(pc, true))
        AddSpeedSample(h->cls[cls], v, t->prev);
    } else {
      AddSpeedSample(g_botSpeed[cls], v, t->prev);
    }
    t->prev[1] = t->prev[0];
    t->prev[0] = v;
  }
  ReleaseSRWLockExclusive(&g_checksLock);
}

// Once a second, while the match runs.
static void SpeedCheckTick(uint8_t *gm) {
  __try {
    if (!IsReadable(gm + OFF_GM_GAMESTATE, 8))
      return;
    uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
    if (!gs || !IsReadable(gs + OFF_GS_MATCH_RUNNING, 2) || !gs[OFF_GS_MATCH_RUNNING] || gs[OFF_GS_MATCH_OVER])
      return;
    if (g_checksGM != gm) { // a new match on this host: start the bots' yardstick afresh
      g_checksGM = gm;
      AcquireSRWLockExclusive(&g_checksLock);
      memset(g_botSpeed, 0, sizeof(g_botSpeed));
      ReleaseSRWLockExclusive(&g_checksLock);
      memset(g_speedTracks, 0, sizeof(g_speedTracks));
      Logf("fair play: speed check running for game mode %p -- every human's and bot's ship sampled once a "
           "second; damage counted through YPawn::TakeDamage%s",
           gm, g_origPawnTakeDamage ? "" : " (NOT hooked: damage check off)");
    }
    DWORD now = GetTickCount();
    for (auto &x : g_speedTracks)
      x.seen = false;
    if (IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16)) {
      uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
      int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
      if (count > 0 && count <= 256 && IsReadable(arr, (size_t)count * 8))
        for (int i = 0; i < count; ++i) {
          uint8_t *pri = arr[i];
          if (!IsReadable(pri, OFF_ACTOR_OWNER + 8))
            continue;
          uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
          if (!IsHumanController(pc) || !IsReadable(pc + OFF_CONTROLLER_PAWN, 8))
            continue;
          SampleShip(*(void **)(pc + OFF_CONTROLLER_PAWN), pc, now);
        }
    }
    uint8_t *sm = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
    if (sm && IsReadable(sm + OFF_SCENE_NPCS, 16)) {
      uint8_t *data = *(uint8_t **)(sm + OFF_SCENE_NPCS);
      int n = *(int32_t *)(sm + OFF_SCENE_NPCS_COUNT);
      if (data && n > 0 && n <= 4096 && IsReadable(data, (size_t)n * NPC_SPAWN_SIZE))
        for (int i = 0; i < n; ++i) {
          void *pawn = ((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(data + (size_t)i * NPC_SPAWN_SIZE + OFF_SCENE_NPC_PAWN);
          if (pawn && !IsHumanShip((uint8_t *)pawn))
            SampleShip(pawn, nullptr, now);
        }
    }
    for (auto &x : g_speedTracks)
      if (x.pawn && !x.seen)
        x = SpeedTrack{}; // destroyed, or no longer flown
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("fair play: EXCEPTION 0x%08X in the speed tick", GetExceptionCode());
  }
}

// At the player's match result: logs the checks, appends them to the result
// path, and clears the player's slot. pri is the player's state (the PRI's
// own counters are what the match result reports).
static void TakeFairPlayChecks(const char *pid, uint8_t *pc, uint8_t *pri, char *path, size_t pathLen) {
  HumanCheck h{};
  SpeedClassStat bots[CHECK_CLASSES];
  AcquireSRWLockExclusive(&g_checksLock);
  if (HumanCheck *p = HumanCheckFor(pc, false)) {
    h = *p;
    *p = HumanCheck{};
  }
  memcpy(bots, g_botSpeed, sizeof(bots));
  ReleaseSRWLockExclusive(&g_checksLock);

  float priDealt = 0, priTaken = 0, priRawTaken = 0, priShieldTaken = 0;
  __try {
    priDealt = *(float *)(pri + OFF_PRI_DAMAGE_WEAPONS) + *(float *)(pri + OFF_PRI_DAMAGE_ABILITIES);
    priTaken = *(float *)(pri + OFF_PRI_DAMAGE_RECEIVED);
    priRawTaken = *(float *)(pri + OFF_PRI_RAW_DAMAGE_RECEIVED);
    priShieldTaken = *(float *)(pri + OFF_PRI_SHIELD_DAMAGE_RECEIVED);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  if (!(priDealt >= 0 && priDealt < 1e9f)) priDealt = 0;
  if (!(priTaken >= 0 && priTaken < 1e9f)) priTaken = 0;
  if (!(priRawTaken >= 0 && priRawTaken < 1e9f)) priRawTaken = 0;
  if (!(priShieldTaken >= 0 && priShieldTaken < 1e9f)) priShieldTaken = 0;

  // Speed, per class flown: "class.sustained.fastest.bot_sustained.bot_samples"
  // (reported for the record; see the note above on why it is not flagged).
  char spd[CHECK_CLASSES * 40 + 8];
  size_t o = 0;
  spd[0] = 0;
  for (int c = 1; c < CHECK_CLASSES; ++c) {
    const SpeedClassStat &s = h.cls[c];
    if (!s.samples)
      continue;
    const SpeedClassStat &b = bots[c];
    o += _snprintf_s(spd + o, sizeof(spd) - o, _TRUNCATE, "%s%d.%d.%d.%d.%d", o ? "," : "", c, (int)s.max3,
                     (int)s.max1, (int)b.max3, b.samples);
  }
  // Not in Turbo TDM (2026-12-22): +600% thrust takes honest ships past the
  // limit (97 of 1385 results flagged, 10 of 11063 in TDM). Still reported.
  bool speedFlag = h.jumps > SPEED_FLAG_JUMPS && !g_featsTurbo;
  char speedWhy[160] = "";
  if (speedFlag)
    _snprintf_s(speedWhy, sizeof(speedWhy), _TRUNCATE, "%d seconds faster than %.0f u/s (largest %.0f units)",
                h.jumps, (double)SPEED_JUMP_UPS, h.maxJump);
  // Damage: the player state's counters against what TakeDamage measured.
  auto disagree = [](double a, double b) {
    if (a < 10000 && b < 10000)
      return false;
    if (a <= 0 || b <= 0)
      return true;
    double r = a / b;
    return r < 0.8 || r > 1.25;
  };
  bool dealtFlag = disagree(priDealt, h.dealt); // received is not comparable (see above)
  Logf("fair play: %s speed [%s] jumps %d (largest %.0f units in a second)%s%s; damage dealt: reported %.0f, "
       "measured %.0f (asked %.0f, %d hits, %.0f to humans)%s; received (not flagged): reported %.0f (raw %.0f, "
       "on shield %.0f), measured %.0f (asked %.0f, %d hits, %.0f without instigator)",
       pid, spd, h.jumps, h.maxJump, speedFlag ? " -- FLAG speed: " : "", speedFlag ? speedWhy : "", priDealt,
       h.dealt, h.dealtAsked, h.hitsDealt, h.dealtToHumans, dealtFlag ? " -- FLAG dealt counters disagree" : "",
       priTaken, priRawTaken, priShieldTaken, h.taken, h.takenAsked, h.hitsTaken, h.takenNoInstigator);
  size_t pl = strlen(path);
  _snprintf_s(path + pl, pathLen - pl, _TRUNCATE,
              "&chk_spd=%s&chk_jumps=%d&chk_dmg_measured=%lld&chk_dmg_hits=%d&chk_recv=%lld&chk_recv_raw=%lld"
              "&chk_recv_shield=%lld&chk_recv_measured=%lld&chk_recv_hits=%d&chk_flags=%s%s",
              spd, h.jumps, (long long)h.dealt, h.hitsDealt, (long long)priTaken, (long long)priRawTaken,
              (long long)priShieldTaken, (long long)h.taken, h.hitsTaken, speedFlag ? "speed." : "",
              dealtFlag ? "dealt." : "");
}

static bool SwitchOn(const char *envName, const char *markerFile);

// The end-of-match TRANSITION itself is deferred, and the rewards go first.
//
// The client gathers its rewards in UYEndOfMatchInitStage (0x32D4B0 ->
// 0x34A1F0 -> UYEndOfMatchDataManager::GatherEomReward 0x340C40), the FIRST
// stage of the end-of-match flow that ClientStartEndOfMatchTransition starts.
// For every fleet ship it looks the ship up in m_shipsXP (0x3FB0D0) and needs
// exactly 13 pools (the EYXPPoolType::MAX array built by 0x332690), else it
// files "ShipXpError: Ship XP pools were not gathered correctly" per ship.
// The rewards reach the client by property replication, so they must be
// written BEFORE the transition RPC leaves, with time to replicate.
//
// History, both verified from client_reports against this log:
//   2026-09-28: stats RPC, then rewards -> a ShipXpError batch per player,
//     0.5 s after "eom rewards: written".
//   2026-09-29 morning: rewards, then the stats RPC 3 s later -> the SAME
//     batches, now 3 s BEFORE "sent ... (deferred)": the gather had already
//     run at the transition, which went out untouched before the write.
// Now: rewards at once, then after EOM_TRANSITION_DELAY_MS the original
// transition, and the stats RPC right after it (the order that fixed the
// black screen). Sent from the game mode's once-a-second timer, which keeps
// running after the match (verified 2026-09-29: "sent ... (deferred)" lines).
//
// The HOST's own local player waits too, and goes LAST (2026-12-27). Its
// end-of-match flow runs on the host like a client's: UnloadSublevels calls
// LevelStreamingStatusChanged on every player controller (one "LogLevel:
// ActivateLevel <map sublevel> 0 0 0" line per controller), so every client is
// told to unload the map, and at LoadLevel/LoadContent the host's ships leave
// the world ("is outside the world bounds", ReplicatedMovement NetSerialize
// failures: all 1842 host logs of 12-26/27 that ran the flow, none earlier in
// the match). While it ran at once and the real players were held 3 s, they
// watched that on their battle screen: 2020 of 2044 client match ends unloaded
// the map before their own flow started (median 2.6 s), 1638 also had ships
// leave the world first (reported as "ship tumbles across screen"). Sent
// right after the clients', the host's 1 s FadeToBlack means its unload
// reaches a client after that client's screen has faded out.
// THEORY, not seen on a screen: that this teardown is the tumbling reported.
//
// The 3 s count from the moment the rewards are written. The answer that
// carries them comes from a worker thread (ResultJob), so a player is first
// held until it is there, at most EOM_RESULT_WAIT_MS; after that the flow
// starts without rewards, and the result is still paid.
#define EOM_TRANSITION_DELAY_MS 3000
#define EOM_RESULT_WAIT_MS 15000
struct PendingEomTransition {
  void *orbitComp;
  uint8_t *pc;
  uint8_t *pri; // unused for the host's own local player
  DWORD due;    // while job is set: when to stop waiting for it
  bool hostOwn; // the host's own local player: no stats RPC, sent last
  ResultJob *job;
};
static PendingEomTransition g_pendingEom[128];

// Personal stats page (the end-of-match "Player Stats" rows).
//
// The client fills UYWidget_EndOfMatchPlayerStatsPage from the array this RPC
// delivers (PRI+0x7D0, set by ClientSetTopPlayerMatchStats; 0x4654D0 makes one
// row per entry, NO filter by player) and each row (0x469280) reads +0x38 the
// comparison, +0x3C the value (float, shown as a number), +0x18 the label
// (FText) and +0x40 the difference to average (%.1f). The code that computed
// these -- UYPlayerMatchStatisticsManager, RetrieveTopStatsForPlayers -- is not
// in this exe (none of its log strings is referenced): it was server-build
// code. So the mod builds the rows from the player's own PRI.
//
// FYPlayerMatchStat, 0x48 bytes (reflection 0x721FF0):
//   +0x00 m_pid (8 bytes, unused by the page)
//   +0x08 m_category FYPlayerMatchStatisticsCategory (reflection 0x7227A0):
//         +0x08 vptr (FTableRowBase), +0x10 m_ID (byte), +0x18 m_name (FText,
//         0x18), +0x30 m_priority (int)
//   +0x38 m_comparison (byte)  +0x3C m_stat (float)  +0x40 m_statDiffToAvg
//   (float)  +0x44 m_medal (byte)
// Enums by registration order (0x6911EE): comparison NONE 0 .. PureStat 5;
// category NONE 0, Assists 1, Kills 2, DoubleKills 3, DamageCausedDestroyer 4
// .. DamageCausedByAbilities 9, PowerUsage 10, Healing 11, ...
//
// Rows: the three categories the PRI holds -- Kills (+0x848), Assists
// (+0x858), "Damage with Modules" (DamageCausedByAbilities, +0x90C). Weapon
// damage is one total on the PRI while the game splits it per target class, so
// it is left out rather than split by guesswork.
//
// Conquest adds its four categories (12-15 by registration order after Healing
// 11: ControlPointsCaptured, ControlPointDefenseKills,
// TotalAmountTerritoryClaimed, TotalAmountTerritoryCleared), first and in the
// table's m_priority order (30, 29, 25, 20). Captures and defence kills are the
// POINT SECURED (55) and POINT DEFENDED (73) counts. GUESS: the two territory
// rows show how often TERRITORY HELD (52) and HARVESTER (54) were earned; the
// original's unit for an "amount" of territory is unknown.
// Labels are the English names
// in DN_PlayerMatchStatistics_DT. Comparison PureStat: the value alone (no
// average to compare against). The label FText is made by the engine's own
// Conv_StringToText body (thunk 0x1E63460 -> 0x19D21F0, FText* (FText* out,
// const FString* in)), so it is a real, ref-counted FText. The rows are
// engine-allocated and never freed (a few hundred bytes per match); the local
// copy in the PRI is the engine's own.
#define RVA_TEXT_FROM_STRING 0x19D21F0
typedef void *(__fastcall *tTextFromString)(void *outText, FStringMin *in);
#define STAT_COMPARISON_PURE 5

static int BuildPlayerMatchStats(uint8_t *pri, TArrayIntMin *out) {
  struct Row {
    uint8_t id;
    const wchar_t *label;
    float value;
  } rows[7];
  int n = 0;
  __try {
    uint8_t *gs = GameStateForPRI(pri);
    if (gs && g_ter.gm && ClassChainContains((UObjectMin *)gs, "YGameState_TER")) {
      rows[n++] = {12, L"Control Points Captured", (float)MatchEventCount(pri, 55)};
      rows[n++] = {13, L"Control Point Defense Kills", (float)MatchEventCount(pri, 73)};
      rows[n++] = {15, L"Enemy Territory Cleared", (float)MatchEventCount(pri, 54)};
      rows[n++] = {14, L"Territory Claimed", (float)MatchEventCount(pri, 52)};
    }
    rows[n++] = {2, L"Kills", (float)*(int32_t *)(pri + OFF_PRI_KILLS)};
    rows[n++] = {1, L"Assists", (float)*(int32_t *)(pri + OFF_PRI_ASSISTS)};
    rows[n++] = {9, L"Damage with Modules", *(float *)(pri + OFF_PRI_DAMAGE_ABILITIES)};
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
  tOperatorNew alloc = (tOperatorNew)(g_base + RVA_OPERATOR_NEW);
  uint8_t *arr = (uint8_t *)alloc((size_t)n * 0x48);
  if (!arr)
    return 0;
  memset(arr, 0, (size_t)n * 0x48);
  tTextFromString mkText = (tTextFromString)(g_base + RVA_TEXT_FROM_STRING);
  for (int i = 0; i < n; ++i) {
    uint8_t *e = arr + i * 0x48;
    e[0x10] = rows[i].id;
    int len = lstrlenW(rows[i].label) + 1;
    wchar_t *buf = (wchar_t *)alloc((size_t)len * sizeof(wchar_t));
    if (!buf)
      return 0;
    memcpy(buf, rows[i].label, (size_t)len * sizeof(wchar_t));
    FStringMin str = {buf, len, len};
    mkText(e + 0x18, &str);
    e[0x38] = STAT_COMPARISON_PURE;
    *(float *)(e + 0x3C) = rows[i].value;
  }
  out->data = (int32_t *)arr;
  out->num = n;
  out->max = n;
  return n;
}

static void SendTopPlayerMatchStats(uint8_t *pc, uint8_t *pri, const char *how) {
  __try {
    if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) != pri ||
        !IsReadable(pri, 0x800)) {
      Logf("eom stats: controller %p / PRI %p is gone; not sent (%s)", pc, pri, how);
      return;
    }
    uint64_t name = *(uint64_t *)(g_base + RVA_FNAME_CLIENT_SET_TOP_PLAYER_MATCH_STATS);
    void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(pri, name);
    if (!fn) {
      Logf("eom stats: ClientSetTopPlayerMatchStats not found on %p; not sent", pri);
      return;
    }
    int rows = 0;
    TArrayIntMin parms = {nullptr, 0, 0}; // TArray<FYPlayerMatchStat>
    rows = BuildPlayerMatchStats(pri, &parms);
    void **vt = *(void ***)pri;
    ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(pri, fn, &parms);
    Logf("eom stats: sent ClientSetTopPlayerMatchStats (%d personal stat rows, %s) to "
         "controller %p PRI %p -- the client's SetupUIWidgets stage waits for it",
         rows, how, pc, pri);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("eom stats: EXCEPTION sending ClientSetTopPlayerMatchStats for %p", pc);
  }
}

// Scoreboard census (read-only, logged once per GameState at the first end-of-match
// transition). The client's YUIScoreboardData::Create (0x4DEC80, log site in its
// cold chunk 0x4DED17) warns "Number of players outside of expected range: N"
// when N, the entries in GameState PlayerArray (+0x470) plus the array at
// +0x508, is more than GameState +0x4F8 + +0x4FC (the players on team 1 and
// team 2, counted by 0x384F80 from each PlayerState's team byte) or below 1. It
// only logs: every entry is still added to the scoreboard data before the check.
// 14+ uploaded client logs show N one above the team sizes, with the host's own
// local player "256" at index 0. THEORY: that player state has team 0 (the
// listen host's local player is on no team), so the host's two counters do not
// include it. This line records the evidence on the host (team byte of every
// entry by kind, and the counters) so the next client warning can be checked
// against it. No behaviour is changed.
static void ScoreboardCensus(uint8_t *pri) {
  static void *s_lastGs = nullptr;
  __try {
    uint8_t *gs = GameStateForPRI(pri);
    if (!gs || gs == s_lastGs || !IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16) || !IsReadable(gs + 0x4F8, 8))
      return;
    uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
    int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
    if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
      return;
    s_lastGs = gs;
    // by kind: human (controller with a connection), local (a player controller
    // with none: the host's own), bot (anything else); team bytes 0/1/2/other.
    int kind[3][4] = {};
    int unreadable = 0;
    for (int i = 0; i < count; ++i) {
      uint8_t *p = arr[i];
      if (!IsReadable(p, OFF_PRI_TEAM + 1) || !IsReadable(p + OFF_ACTOR_OWNER, 8)) {
        ++unreadable;
        continue;
      }
      uint8_t *c = *(uint8_t **)(p + OFF_ACTOR_OWNER);
      int k = 2;
      if (IsReadable(c, OFF_PC_NETCONNECTION + 8) && ClassChainContains((UObjectMin *)c, "PlayerController"))
        k = *(void **)(c + OFF_PC_NETCONNECTION) ? 0 : 1;
      int t = p[OFF_PRI_TEAM];
      ++kind[k][t > 2 ? 3 : t];
    }
    int t1 = *(int32_t *)(gs + 0x4F8), t2 = *(int32_t *)(gs + 0x4FC);
    Logf("scoreboard census: PlayerArray %d entries (%d unreadable); GameState team counters %d + %d = %d; "
         "by team byte [none/1/2/other]: humans %d/%d/%d/%d, local players %d/%d/%d/%d, bots/other %d/%d/%d/%d; "
         "the client warns 'outside of expected range' when entries > counters",
         count, unreadable, t1, t2, t1 + t2, kind[0][0], kind[0][1], kind[0][2], kind[0][3], kind[1][0],
         kind[1][1], kind[1][2], kind[1][3], kind[2][0], kind[2][1], kind[2][2], kind[2][3]);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("scoreboard census: EXCEPTION");
  }
}

// The deferred half: the game's own transition, then the stats RPC (not for the
// host's own local player, whose "client RPC" would run in-process).
static void SendEomTransition(void *orbitComp, uint8_t *pc, uint8_t *pri, const char *how,
                              bool hostOwn = false) {
  bool ok = false;
  __try {
    ok = IsReadable(pc, OFF_PC_ORBIT_COMPONENT + 8) &&
         *(void **)(pc + OFF_PC_ORBIT_COMPONENT) == orbitComp;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    ok = false;
  }
  if (!ok) {
    Logf("eom transition: controller %p left before its end-of-match transition (%s)", pc, how);
    return;
  }
  g_origClientStartEomTransition(orbitComp);
  if (hostOwn) {
    Logf("eom transition: the host's own end-of-match flow started (controller %p, %s); it unloads "
         "the map for every client", pc, how);
    return;
  }
  Logf("eom transition: ClientStartEndOfMatchTransition sent to controller %p (%s)", pc, how);
  ScoreboardCensus(pri);
  SendTopPlayerMatchStats(pc, pri, how);
}

// Game thread, once a second (HookGameModeTimer). Remote players first; the
// host's own local player only once none of them is still held.
static void FlushPendingEomStats() {
  DWORD now = GetTickCount();
  for (auto &j : g_resultJobs) {
    if (InterlockedCompareExchange(&j.state, 0, 0) != RESULT_DONE)
      continue;
    FinishMatchResult(&j);
    for (auto &p : g_pendingEom)
      if (p.pc && p.job == &j) {
        p.job = nullptr;
        p.due = now + EOM_TRANSITION_DELAY_MS;
      }
    InterlockedExchange(&j.state, RESULT_FREE);
  }
  bool remoteHeld = false;
  for (auto &p : g_pendingEom) {
    if (!p.pc || p.hostOwn)
      continue;
    if ((int32_t)(now - p.due) < 0) {
      remoteHeld = true;
      continue;
    }
    if (p.job) {
      p.job->tooLate = true; // game thread only; the worker never reads it
      Logf("eom transition: no answer for %s in %d ms; starting without rewards", p.job->pid, EOM_RESULT_WAIT_MS);
    }
    PendingEomTransition q = p;
    p.pc = nullptr;
    SendEomTransition(q.orbitComp, q.pc, q.pri, "deferred");
  }
  if (remoteHeld)
    return;
  for (auto &p : g_pendingEom) {
    if (p.pc && p.hostOwn && (int32_t)(now - p.due) >= 0) {
      PendingEomTransition q = p;
      p.pc = nullptr;
      SendEomTransition(q.orbitComp, q.pc, q.pri, "after the players", true);
    }
  }
}

static void __fastcall HookClientStartEomTransition(void *orbitComp) {
  uint8_t *pc = nullptr, *pri = nullptr, *hostPc = nullptr;
  __try {
    pc = *(uint8_t **)((uint8_t *)orbitComp + OFF_COMPONENT_OWNER);
    if (!IsReadable(pc, OFF_PC_ORBIT_COMPONENT + 8) ||
        *(void **)(pc + OFF_PC_ORBIT_COMPONENT) != orbitComp) {
      Logf("eom stats: orbit component %p has no matching controller; not sent",
           orbitComp);
      pc = nullptr;
    } else if (!*(void **)(pc + OFF_PC_NETCONNECTION)) {
      hostPc = pc; // the host's own local player: held too, see above
      pc = nullptr;
    } else {
      pri = *(uint8_t **)(pc + OFF_PC_PLAYER_STATE);
      if (!IsReadable(pri, 0x800)) {
        Logf("eom stats: controller %p has no player state; not sent", pc);
        pc = nullptr;
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("eom stats: EXCEPTION reading the controller of %p", orbitComp);
    pc = nullptr;
  }
  bool hostHeld = false;
  if (hostPc) {
    for (auto &p : g_pendingEom) {
      if (!p.pc) {
        p = {orbitComp, hostPc, nullptr, GetTickCount() + EOM_TRANSITION_DELAY_MS, true, nullptr};
        hostHeld = true;
        Logf("eom transition: the host's own end-of-match flow held until the players' have started");
        break;
      }
    }
  }
  if (!pc && !hostHeld) {
    // Unknown controller, or no free slot for the host's own: transition now.
    g_origClientStartEomTransition(orbitComp);
  }
  // Rewards (FinishMatchResult writes them) -- before the deferred transition.
  ResultJob *job = ReportMatchResult(orbitComp);
  if (!pc) {
    if (job)
      job->tooLate = true; // its transition has gone out above
    return;
  }
  for (auto &p : g_pendingEom) {
    if (!p.pc) {
      p = {orbitComp, pc, pri, GetTickCount() + (job ? EOM_RESULT_WAIT_MS : EOM_TRANSITION_DELAY_MS), false, job};
      Logf("eom transition: controller %p held until %d ms after its rewards are written, so they "
           "replicate before the client's end-of-match init stage gathers them",
           pc, EOM_TRANSITION_DELAY_MS);
      return;
    }
  }
  if (job)
    job->tooLate = true;
  SendEomTransition(orbitComp, pc, pri, "queue full, immediate");
}

// ---------------------------------------------------------------------------
// Scoring table (issue #67): every score was 0.
//
// The host scores every event (kill, assist, ...) from a table it copies out of
// the YMmogbrain subsystem: UYScoringEventManager::InitializeData (0x423610) ->
// 0x423590 -> 0x423450 copies subsystem +0x43F8/+0x4408/+0x4460, but only when
// the "present" flag at +0x4470 is set. The one writer of that block is the
// reply parser 0x2A75740, which a logged-in game runs when mmogbrain answers
// its scoring request (dispatcher 0x2A2574D, slot +0x3680). The host never logs
// in, so the flag stayed 0 and every event was worth 0 -- kills, deaths and
// damage were counted, the SCORE was not. (Verified from the exe 2026-09-28.)
//
// So, before InitializeData runs, this fetches the scoring document from
// mmogbrain (GET /battle/scoring, loopback) and feeds it through the client's
// OWN decoder and parser -- supplying the data a logged-in game would have had,
// not writing a score:
//
//   1. A one-slot response holder, laid out like the client's (slot array at
//      +0x27F0, 0x88 bytes each): key +0x00, state +0x14, chunk list +0x18
//      (each chunk = next pointer + 0x7FF8 data bytes), length +0x7C. The
//      reader's Read (0x2A7BE30 -> 0x2A7BFB0) only walks that chunk list.
//   2. A reader initialised by 0x2A57080 and pointed at it the way 0x2A65850
//      does after matching a request id: +0x38 holder, +0x40 slot, +0x08 = 0.
//   3. 0x2A3E450(reader, root) decodes the document into the node tree, as
//      the dispatcher does for every reply (0x2A23539).
//   4. 0x2A75740(subsystem + 0x43F8, root) parses ScoringTable and
//      ScoringParamsTable and sets the flag (+0x78 of that block = +0x4470).
//
// The subsystem is found exactly as 0x423450 finds it: FName("YMmogbrain")
// (0xC9CF20) -> FindModule (0xCA9060) -> vtable +0x48.
// ---------------------------------------------------------------------------

#define RVA_SCORING_INIT_DATA 0x423610 // UYScoringEventManager::InitializeData
#define RVA_SCORING_COPY 0x423450      // copies the subsystem block; arg 2 = mode name
#define RVA_FNAME_FROM_ANSI 0xC9CF20
#define RVA_FIND_MODULE 0xCA9060
#define RVA_MMOG_READER_INIT 0x2A57080
#define RVA_MMOG_DECODE 0x2A3E450
#define RVA_SCORING_PARSE 0x2A75740
#define OFF_MMOG_SCORING 0x43F8
#define OFF_MMOG_SCORING_PRESENT 0x4470
#define OFF_MMOG_SLOTS 0x27F0
#define MMOG_SLOT_SIZE 0x88
#define MMOG_CHUNK_DATA 0x7FF8

typedef void *(__fastcall *tFNameFromAnsi)(void *out, const char *name, int findType);
typedef void *(__fastcall *tFindModule)(uint64_t name);
typedef void *(__fastcall *tModuleGetClient)(void *module);
typedef void *(__fastcall *tMmogReaderInit)(void *reader);
typedef void(__fastcall *tMmogDecode)(void *reader, void *root);
typedef void(__fastcall *tScoringParse)(void *dest, void *root);
typedef void(__fastcall *tScoringInitData)(void *mgr);
typedef void(__fastcall *tScoringCopy)(void *table, void *modeName);

static tScoringInitData g_origScoringInitData = nullptr;
static tScoringCopy g_origScoringCopy = nullptr;

static uint8_t *MmogClient() {
  uint64_t name[2] = {};
  void *fn = ((tFNameFromAnsi)(g_base + RVA_FNAME_FROM_ANSI))(name, "YMmogbrain", 1);
  if (!fn)
    return nullptr;
  void *module = ((tFindModule)(g_base + RVA_FIND_MODULE))(*(uint64_t *)fn);
  if (!module || !IsReadable(module, 8))
    return nullptr;
  void **vt = *(void ***)module;
  if (!IsReadable(vt, 0x50))
    return nullptr;
  return (uint8_t *)((tModuleGetClient)vt[0x48 / 8])(module);
}

// Runs the document through the client's decoder and scoring parser. Returns
// the number of rows the parser stored, or -1.
static int ParseScoringDocument(uint8_t *client, const uint8_t *doc, int len) {
  // Response holder with one slot. Deliberately never freed: the parser copies
  // what it needs, and this runs once per host process.
  uint8_t *holder = (uint8_t *)calloc(1, OFF_MMOG_SLOTS + MMOG_SLOT_SIZE);
  if (!holder)
    return -1;
  uint8_t *slot = holder + OFF_MMOG_SLOTS;
  *(int32_t *)(slot + 0x14) = 6; // complete
  void **link = (void **)(slot + 0x18);
  for (int off = 0; off < len; off += MMOG_CHUNK_DATA) {
    int n = len - off < MMOG_CHUNK_DATA ? len - off : MMOG_CHUNK_DATA;
    uint8_t *chunk = (uint8_t *)calloc(1, 8 + MMOG_CHUNK_DATA);
    if (!chunk)
      return -1;
    memcpy(chunk + 8, doc + off, n);
    *link = chunk;
    link = (void **)chunk;
  }
  *(int32_t *)(slot + 0x7C) = len;

  uint8_t *reader = (uint8_t *)calloc(1, 0x100);
  uint8_t *root = (uint8_t *)calloc(1, 0x100);
  if (!reader || !root)
    return -1;
  ((tMmogReaderInit)(g_base + RVA_MMOG_READER_INIT))(reader);
  *(void **)(reader + 0x38) = holder;
  *(int32_t *)(reader + 0x40) = 0;
  *(int32_t *)(reader + 0x08) = 0;

  __try {
    ((tMmogDecode)(g_base + RVA_MMOG_DECODE))(reader, root);
    Logf("scoring: decoded %d bytes -> root has %d fields", len, *(int32_t *)(root + 0x20));
    ((tScoringParse)(g_base + RVA_SCORING_PARSE))(client + OFF_MMOG_SCORING, root);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("scoring: EXCEPTION 0x%08X while decoding/parsing the table", GetExceptionCode());
    return -1;
  }
  return *(int32_t *)(client + OFF_MMOG_SCORING + 8);
}

static void FeedScoringTable() {
  uint8_t *client = nullptr;
  __try {
    client = MmogClient();
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    client = nullptr;
  }
  if (!client || !IsReadable(client + OFF_MMOG_SCORING, 0x80)) {
    Logf("scoring: YMmogbrain subsystem not found; scores stay 0");
    return;
  }
  if (client[OFF_MMOG_SCORING_PRESENT]) {
    Logf("scoring: table already present (%d rows)", *(int32_t *)(client + OFF_MMOG_SCORING + 8));
    return;
  }
  static char buf[256 * 1024];
  const char *body;
  int n;
  if (!HttpGetLoopbackRaw("/battle/scoring", buf, (int)sizeof(buf), &body, &n) || n <= 6) {
    Logf("scoring: GET /battle/scoring failed; scores stay 0");
    return;
  }
  int rows = ParseScoringDocument(client, (const uint8_t *)body, n);
  Logf("scoring: table %s -- %d rows, present flag %d",
       rows > 0 && client[OFF_MMOG_SCORING_PRESENT] ? "LOADED" : "NOT loaded", rows,
       client[OFF_MMOG_SCORING_PRESENT]);
}

static void __fastcall HookScoringInitData(void *mgr) {
  FeedScoringTable();
  g_origScoringInitData(mgr);
}

// Logs the mode name the table is filtered by: a row counts only when its
// GameModes lists it (0x424190). mmogbrain lists every alias; this line shows
// which one the host actually uses.
static void __fastcall HookScoringCopy(void *table, void *modeName) {
  const wchar_t *mode = L"";
  __try {
    if (modeName && *(int32_t *)((uint8_t *)modeName + 8) > 0)
      mode = *(const wchar_t **)modeName;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    mode = L"?";
  }
  // Team Elimination has NO mode name, and with the table loaded both TE
  // matches crashed the host a few minutes in (11:40 and 16:02 on 2026-09-28:
  // EXCEPTION_ACCESS_VIOLATION reading 0xfffffff8, the same in both); the two
  // TE matches before the table existed ended cleanly. An empty mode name
  // makes the filter (0x424190) take EVERY row, so TE ran the table with no
  // mode context. GUESS: some reward/ribbon path looks the mode up and reads
  // through a missing entry (null - 8). The crashing function is not
  // identified (no minidump: this DLL stubs WER). So an empty mode builds no
  // table -- TE scores 0, as before, and does not crash.
  //
  // CHANGED 2026-09-29: hosts now report TE's mode as "TE" (the ?game=TE
  // match URL), so the empty-name guard stopped firing and the table was built
  // for TE again -- and ALL 7 TE matches since 2026-09-28 crashed the same way
  // (7 of 7 AVs reading 0xfffffff8 were ?game=TE; no TDM match had one), 3-5
  // min in: about when TE's first ROUND ends. GUESS: a round end scores an
  // event the table leaves out on purpose (Winner/MatchEnd, excluded because
  // they overflowed the host at EndMatch) and reads through the missing row.
  // Until the crash handler below names the function, TE gets no table.
  //
  // RE-ENABLED 2026-10-26. TE was the only mode with no scoring at all (4 results,
  // 0 events, against 108 of 111 in TDM). The likeliest cause of those crashes
  // is the ClientAddAchievement loop (the re-entrancy guard on 0x5E50C0
  // below, wrongly first named ClientApplyRespawnFilter): every ribbon for the
  // host's own local player called the RPC stub again, forever. TDM met it at
  // EndMatch, where its ribbons go; TE with a table awarded ribbons mid-match,
  // "3-5 min in" -- there were no TE rounds then for a round end to explain it
  // (the game mode is stripped, see "Team Elimination rounds"). The guard is
  // installed on every host now and fires (45 times in one host log); it was
  // written the day after the TE skip (2026-09-29), so every TE match since has
  // run without the table and the guard was never tested against TE. NOT
  // verified in a TE match.
  //
  // WRONG (2026-10-26): with the table back, both TE matches crashed the same
  // way at the player's first capital-ship kill (CaptainKill_SameTier and
  // FinalBlow scored, the fault within 1 ms). The cause is the TE-only
  // Predator row: its scorer 0x3EFF60 reads the last m_rounds entry with no
  // empty check (see TeAppendRound). The TE section now keeps that entry open.
  bool isTE = mode[0] == L'T' && mode[1] == L'E' && mode[2] == 0;
  (void)isTE;
  if (!mode[0]) {
    Logf("scoring: mode \"%ls\" -- table not built, scores stay 0 in this mode (no mode name)", mode);
    return;
  }
  Logf("scoring: building the match table for mode \"%ls\"", mode);
  g_origScoringCopy(table, modeName);
  LoadRibbonRules(mode);
}


// SwitchOn reports whether an env var is "1" or a marker file sits beside the
// executable. Two ways because the spawner inherits its environment but a file
// survives however the operator starts the service.
//
// Kept only for smoke tests and for features not yet verified live (2026-11-01:
// 38 switches for features verified live were removed, and those features are
// simply always on). A new feature gets no switch unless it is genuinely risky;
// remove its switch once a live match has confirmed it.
static bool SwitchOn(const char *envName, const char *markerFile) {
  char buf[8];
  DWORD n = GetEnvironmentVariableA(envName, buf, sizeof(buf));
  if (n == 1 && buf[0] == '1')
    return true;

  char path[MAX_PATH];
  if (!GetModuleFileNameA(NULL, path, MAX_PATH))
    return false;
  char *slash = strrchr(path, '\\');
  if (!slash)
    return false;
  strcpy_s(slash + 1, sizeof(path) - (slash + 1 - path), markerFile);
  return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

// Installs one single-argument hook and reports it either way.
// ===========================================================================
// Havoc (from PR #80, starveil-bunny). Wave director, wave and kill XP,
// between-wave upgrades, respawn ship switch. Installed only on hosts started
// with -GameMode=Havoc.
// ===========================================================================
#define RVA_SCENE_START_COMBAT 0x2681A0    // (sceneMgr, bool notifyLevelScript); no-op unless +0x444
#define OFF_SCENE_COMBAT_NOT_STARTED 0x444 // byte; tick spawns nothing while set
typedef void(__fastcall *tSceneStartCombat)(void *scene, uint8_t notifyLevelScript);
typedef void(__fastcall *tExecThunk)(void *ctx, uint8_t *stack, void *result);
static inline int HvcMax(int a, int b) { return a > b ? a : b; }

// ---------------------------------------------------------------------------
// Havoc respawn ship (UYLoadoutManager::ActivateLoadout, 0x336C90)
//
// Picking another ship on the Havoc respawn screen shows its icon but
// respawns the old one; the host logs "ActivateLoadout | Loadout
// [Default__VH_HVC_UTI_AssaultM_Loadout_T2_BP_C] is not valid" per attempt.
// ActivateLoadout(mgr, loadout, bool r8b) (.pdata ENTRY 0x336C90-0x336D9A)
// bails unless 0x33C680(mgr, loadout) is true; on success it stores the
// loadout at mgr+0x208 (0x336DBB).
//
// 0x33C680:
//   1. scan every manager group (+0x108 array, count +0x110, 0x30-byte
//      entries: TArray of loadout ptrs, type byte +0x28) for the loadout;
//   2. no filter (mgr+0x200 null): found in a type-4 group (0x33C840
//      collects type 4, 0x33C8C0 hit -> 0x33C825) -> FALSE; not found ->
//      0x33CA66 -> TRUE;
//   3. with a filter: found in a type-2 group and filter+0x28 == 0 -> FALSE;
//      otherwise switch on loadout+0xD8 (ship class, 1..15, table 0x33CA90):
//      each case needs two filter bytes in +0x29..+0x3C (family + class
//      allow flags) -> true only if both set; out of range -> TRUE.
// Havoc clears the filter at match start ("ClearLoadoutFilter | In Havoc we
// do not want to reactivate the previous loadout ID here!"), and the five
// Havoc ships sit in a type-4 group (LoadLoadoutFilterLoadouts, "Loading
// loadout filter VH_LoadoutFilter_Havoc_DA"), so every respawn pick fails
// step 2. With the filter still set, the first pick passes. Whatever the
// original server did on respawn (restore the filter or bypass the gate) is
// not in this exe.
//
// The loadout object is a native YShipLoadout named Default__VH_HVC_*_C, so
// a class or name-prefix test does not identify it. The hook keys on the
// failing arm instead: gate FALSE with no filter. While the original
// ActivateLoadout runs, the gate is hooked to answer TRUE for exactly that
// loadout. Installed only on Havoc hosts. Logs every call (first 40).
// ---------------------------------------------------------------------------
#define RVA_ACTIVATE_LOADOUT 0x336C90
#define RVA_LOADOUT_IS_REGISTERED 0x33C680
#define OFF_LOADOUT_MGR_FILTER 0x200
#define OFF_LOADOUT_MGR_ACTIVE 0x208
typedef void(__fastcall *tActivateLoadout)(void *mgr, void *loadout, uint8_t flag);
static tActivateLoadout g_origActivateLoadout = nullptr;

typedef bool(__fastcall *tLoadoutGate)(void *mgr, void *loadout);
static tLoadoutGate g_origLoadoutGate = nullptr;
static void *volatile g_forceValidLoadout = nullptr;

static bool __fastcall HookLoadoutGate(void *mgr, void *loadout) {
  if (loadout && loadout == g_forceValidLoadout)
    return true;
  return g_origLoadoutGate(mgr, loadout);
}

static void __fastcall HookActivateLoadout(void *mgr, void *loadout, uint8_t flag) {
  static int s_logged = 0;
  uint8_t *m = (uint8_t *)mgr;
  if (!m || !loadout || !IsReadable(m + OFF_LOADOUT_MGR_ACTIVE, 8) || !IsReadable(loadout, sizeof(UObjectMin))) {
    g_origActivateLoadout(mgr, loadout, flag);
    return;
  }
  bool valid = g_origLoadoutGate(mgr, loadout);
  void *filter = *(void **)(m + OFF_LOADOUT_MGR_FILTER);
  const char *name = NameText(((UObjectMin *)loadout)->Name);
  const char *fname = filter && IsReadable(filter, sizeof(UObjectMin)) ? NameText(((UObjectMin *)filter)->Name) : nullptr;
  // The respawn screen offers only the five VH_HVC_* ships the filter's
  // m_specialLoadouts lists.
  // GUESS: no non-Havoc-ship ActivateLoadout reaches here with filter null.
  bool force = !valid && !filter;
  if (force)
    g_forceValidLoadout = loadout;
  g_origActivateLoadout(mgr, loadout, flag);
  if (force)
    g_forceValidLoadout = nullptr;
  if (s_logged < 40) {
    ++s_logged;
    void *active = *(void **)(m + OFF_LOADOUT_MGR_ACTIVE);
    const char *an = active && IsReadable(active, sizeof(UObjectMin)) ? NameText(((UObjectMin *)active)->Name) : nullptr;
    Logf("loadout: ActivateLoadout(%p, %s, %u) gate %d, filter %s, class byte %u%s -> active %s", mgr,
         name ? name : "?", flag, valid, fname ? fname : (filter ? "?" : "none"), ((uint8_t *)loadout)[0xD8],
         force ? ", gate forced for Havoc ship" : "", an ? an : "?");
  }
}

// Offset_Internal (+0x50) of the reflected property `name` on obj's class
// chain, or -1.
static int PropOffset(UObjectMin *obj, const char *name) {
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return -1;
  for (UObjectMin *cls = obj->Class; cls && IsReadable(cls, 0x40); cls = *(UObjectMin **)((uint8_t *)cls + OFF_USTRUCT_SUPER))
    for (UObjectMin *f = *(UObjectMin **)((uint8_t *)cls + 0x38); f && IsReadable(f, 0x58); f = *(UObjectMin **)((uint8_t *)f + 0x28)) {
      const char *fn = NameText(f->Name);
      if (fn && !strcmp(fn, name) && strcmp(ClassNameOf(f), "Function"))
        return (int)*(uint32_t *)((uint8_t *)f + 0x50);
    }
  return -1;
}

// ---------------------------------------------------------------------------
// Havoc wave director (Havoc hosts).
//
// Without this, Havoc loads and fighter swarms fight, but no wave ever starts
// (no big ships, no wave timer). The server half of the wave
// loop is compiled out of this build: AYGameMode_Horde StartFirstWave /
// EndCurrentWave / CheckWaveOver and AYGameMode_Havoc OnWaveStartDelayTimerOver
// / OnWaveCompleteTimerOver all share the empty exec thunk 0x74C640 (UFunction
// Func +0xB0, runtime reflection dump), and OnSwitchToState's body
// is the bare `ret` at 0x1AA9450. What survives is the game-state side:
//   AYGameState_Havoc::EnterNewState(gs, state) 0x36BC00 -- fires the BP
//     OnEnter*State events of GameState_Havoc_BP and ClientHavocStateChanged
//     (0x5E5440); 0 UpgradeSelection, 1 WaveStarting, 2 WaveInProgress,
//     3 WaveComplete, 4 GameOver.
//   AYGameState_Horde OnRep_WaveStateChanged body 0x39E010(gs) -- reads
//     m_currentWaveState and fires the level script OnHordeWaveStarting /
//     Started / Ended events, then BP HordeWaveStateChanged.
// Property offsets (UProperty Offset_Internal +0x50, reflection dump, the
// Horde ones match the disassembly of 0x39E010):
#define OFF_HVC_GM_WAVE_COMPLETE_DUR 0xA70  // float m_waveCompleteDuration
#define OFF_HVC_GM_UPGRADE_DUR 0xA74        // int   m_upgradeSelectionDuration
#define OFF_HVC_GM_WAVE_START_DELAY 0xA78   // int   m_waveStartDelayDuration
#define OFF_HVC_GM_PVE_EVENT_MANAGER 0xA10  // m_pveEventManager
#define OFF_HVC_GS_IS_MATCH_STARTED 0x569   // AYGameState::m_isMatchStarted
#define OFF_HVC_GS_NUM_ALIVE 0x1E58         // AYGameState_PVE::m_numAliveEnemies
#define OFF_HVC_GS_KILLED 0x1F40            // m_numEnemiesKilledThisWave
#define OFF_HVC_GS_MAX_WAVE_ENEMIES 0x1F44  // m_maxWaveEnemies
#define OFF_HVC_GS_MAX_WAVES 0x1F48         // m_maxNumberOfWaves
#define OFF_HVC_GS_WAVE_INDEX 0x1F4C        // m_currentWaveIndex
#define OFF_HVC_GS_WAVE_STATE 0x1F50        // m_currentWaveState (EYHordeWaveState)
#define OFF_HVC_GS_WAVE_DURATION 0x1F58     // m_currentWaveDuration
#define OFF_HVC_GS_HAVOC_STATE 0x2018       // m_currentHavocState
#define OFF_HVC_GS_WAVES_REACHED 0x2024     // m_wavesReached
#define OFF_HVC_GS_EVENT_STARTED 0x2120     // GameState_Havoc_BP EventStarted
#define OFF_HVC_GS_HORDE_MANAGER 0x2128     // GameState_Havoc_BP HordeManager
#define OFF_HVC_GM_ON_PVE_MODE_STARTED 0xA00 // AYGameMode_PVE::OnPVEModeStarted (multicast)
// AYGameMode_PVE::OnAnyNPCKilled (multicast, +0x9E0). GameState_Havoc_BP binds
// OnAnyNPCKilled_Event(KilledYPawn obj @0, KilledNPCID int @8; parms 12 B) to
// it; when EnableEnemiesDropXP has opened the gate, the event spawns
// AlliedBuffPod_HavocXP_Pickup_Standard_BP (boss: _Boss_B) at the pawn's
// transform, and picking that up calls GameMode_Havoc.AddXPForGroup(HavocXP)
// -- the per-kill XP. Nothing on the host broadcast it (the server-side
// death path went with the server build), so kills gave no XP and +0x1F40
// stayed 0.
#define OFF_HVC_GM_ON_ANY_NPC_KILLED 0x9E0
#define OFF_HVC_GS_PVE_EVENT_MANAGER 0x1E68 // AYGameState_PVE::m_pveEventManager
#define OFF_HVC_GS_ON_WAVE_STATE_CHANGED 0x1F20 // AYGameState_Horde::OnHordeWaveStateChanged
#define OFF_HVC_HM_GAME_MODE 0x4B8          // PVE_HordeManager_BP GameMode
// YPVEEventManager::m_combatSceneManager (reflection: ObjectProperty +0x3C0).
// PVE_HordeManager_BP.SpawnWaveInitialEnemies hands it to
// PVE_EnemyGroupSpawn_Component.SpawnPVEEnemyGroupEvent, whose only spawn is
// CombatSceneManager.AddNPCSpawnByDataset (bytecode via tools/bpdump +
// bpcompact.py) -- a null context would skip the call silently.
// Not the no-spawn cause: the field is already set to the world's
// YAICombatSceneManager before the director runs; the fill below is a guard.
#define OFF_PVE_EM_COMBAT_SCENE_MANAGER 0x3C0
#define OFF_HVC_HM_WAVES 0x4A8              // PVE_HordeManager_BP Waves (TArray)
#define RVA_MULTICAST_BROADCAST_NOPARMS 0x2322A0 // (delegate*, parms*): EnterNewState's own broadcasts
#define RVA_HVC_ENTER_NEW_STATE 0x36BC00
#define RVA_HORDE_WAVE_STATE_CHANGED 0x39E010

// Calls a parameterless UFunction (BP event) by name through ProcessEvent.
static bool CallNoParms(void *obj, const wchar_t *name) {
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return false;
  FNameMin n = {};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, name, 1 /* FNAME_Add */);
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(obj, *(uint64_t *)&n);
  if (!fn)
    return false;
  alignas(16) uint8_t parms[256] = {};
  void **vt = *(void ***)obj;
  ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(obj, fn, parms);
  return true;
}

// Calls a UFunction whose parameters are a wave state (byte/enum) and a wave
// index (int), filled by type from the function's own parameter list.
static bool CallWaveEvent(void *obj, const wchar_t *name, int state, int wave) {
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return false;
  FNameMin n = {};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, name, 1 /* FNAME_Add */);
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(obj, *(uint64_t *)&n);
  if (!fn || !IsReadable((uint8_t *)fn + 0x92, 2))
    return false;
  alignas(16) uint8_t parms[256] = {};
  char desc[160] = "";
  int o = 0;
  UObjectMin *pp = *(UObjectMin **)((uint8_t *)fn + 0x38);
  for (int j = 0; pp && j < 8 && IsReadable(pp, 0x58); ++j) {
    uint32_t off = *(uint32_t *)((uint8_t *)pp + 0x50);
    const char *pc = ClassNameOf(pp);
    if (off < sizeof parms - 4) {
      if (!strcmp(pc, "ByteProperty") || !strcmp(pc, "EnumProperty"))
        parms[off] = (uint8_t)state;
      else if (!strcmp(pc, "IntProperty"))
        *(int32_t *)(parms + off) = wave;
    }
    const char *pn = NameText(pp->Name);
    o += snprintf(desc + o, sizeof desc - o > 0 ? sizeof desc - o : 0, " %s:%s@%x", pn ? pn : "?", pc, off);
    pp = *(UObjectMin **)((uint8_t *)pp + 0x28);
  }
  void **vt = *(void ***)obj;
  ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(obj, fn, parms);
  static int s_logged = 0;
  if (s_logged++ < 8)
    Logf("havoc: called %ls(%d, %d) on %s; parms%s", name, state, wave, ClassNameOf(obj), desc);
  return true;
}

static int DelegateBound(const uint8_t *p) { return IsReadable(p + 8, 4) ? *(const int32_t *)(p + 8) : -1; }

// The compiled-out natives the BPs still call. Their exec thunk 0x74C640
// (P_FINISH, then the bare `ret` 0x1AA9450) is shared by every parameterless
// stub; CalledNativeName names the UFunction being run. Each call is
// logged once per name and recorded for the director.
#define RVA_EMPTY_EXEC_THUNK 0x74C640
static volatile LONG g_hvcBpEnd = 0; // 1 PlayersWin, 2 PlayersLose: the BP asked the run to end
static tExecThunk g_origEmptyExecThunk = nullptr;
static volatile LONG g_hvcEndWaveCalls = 0, g_hvcPlayersWinCalls = 0, g_hvcPlayersLoseCalls = 0;

// Which native is running. A script call hands the native the CALLER's
// FFrame, so FFrame::Node (+0x10) is the calling function, not the stub. The
// callee is the EX_FinalFunction / EX_CallMath
// operand, the UFunction* just before the parameters: Code (+0x20) - 8 on
// entry. Falls back to Node when that is not a readable *Function object
// (an EX_VirtualFunction carries an FName there instead).
static const char *CalledNativeName(uint8_t *stack) {
  uint8_t *code = IsReadable(stack + 0x20, 8) ? *(uint8_t **)(stack + 0x20) : nullptr;
  if (code && IsReadable(code - 8, 8)) {
    UObjectMin *fn = *(UObjectMin **)(code - 8);
    if (IsReadable(fn, sizeof(UObjectMin)) && IsReadable(fn->Class, sizeof(UObjectMin))) {
      const char *cn = NameText(fn->Class->Name);
      if (cn && strstr(cn, "Function"))
        return NameText(fn->Name);
    }
  }
  UObjectMin *node = IsReadable(stack + 0x10, 8) ? *(UObjectMin **)(stack + 0x10) : nullptr;
  return IsReadable(node, sizeof(UObjectMin)) ? NameText(node->Name) : nullptr;
}

static void __fastcall HookEmptyExecThunk(void *ctx, uint8_t *stack, void *result) {
  const char *n = CalledNativeName(stack);
  g_origEmptyExecThunk(ctx, stack, result);
  if (!n)
    return;
  if (!strcmp(n, "EndCurrentWave"))
    InterlockedIncrement(&g_hvcEndWaveCalls);
  else if (!strcmp(n, "PlayersWin") || !strcmp(n, "PlayersLose")) {
    // The run's end. Compiled out like the wave loop, so nothing ends the
    // match yet: logged on every call to learn when the BP decides it.
    LONG c = InterlockedIncrement(!strcmp(n, "PlayersWin") ? &g_hvcPlayersWinCalls : &g_hvcPlayersLoseCalls);
    InterlockedCompareExchange(&g_hvcBpEnd, !strcmp(n, "PlayersWin") ? 1 : 2, 0);
    uint8_t *gs = IsReadable((uint8_t *)ctx + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)((uint8_t *)ctx + OFF_GM_GAMESTATE) : nullptr;
    bool havocGs = gs && IsReadable(gs + OFF_HVC_GS_WAVES_REACHED, 4) && ClassChainContains((UObjectMin *)gs, "YGameState_Havoc");
    Logf("havoc: BP called %s on %s (call %ld; wave %d of %d, waves reached %d) -- the director ends the run", n,
         ClassNameOf(ctx), c, havocGs ? *(int32_t *)(gs + OFF_HVC_GS_WAVE_INDEX) : -1,
         havocGs ? *(int32_t *)(gs + OFF_HVC_GS_MAX_WAVES) : -1, havocGs ? *(int32_t *)(gs + OFF_HVC_GS_WAVES_REACHED) : -1);
  }
  static char s_seen[16][48];
  static int s_nseen = 0;
  for (int i = 0; i < s_nseen; ++i)
    if (!strcmp(s_seen[i], n))
      return;
  if (s_nseen < 16)
    snprintf(s_seen[s_nseen++], sizeof s_seen[0], "%s", n);
  Logf("havoc: BP called compiled-out native %s on %s (first call)", n, ClassNameOf(ctx));
}

// AddNPCToEnemyList(int npcId), which PVE_EnemyGroupSpawn_Component calls on
// YGameMode_PVE right after AddNPCSpawnByDataset for every enemy that
// CountForWave, is compiled out too: its exec thunk 0x742E90 reads the int and
// calls the bare `ret` 0x1AA9450. That thunk is shared by 34 one-int natives
// (LEA r8 refs in the StaticRegisterNatives blocks), so the hook does the
// thunk's own work -- FFrame::Step (0xD5D250: stack, stack->Object +0x18,
// &result) when Code (+0x20) is set, else StepExplicitProperty (0xD5D280) on
// PropertyChainForCompiledIn (+0x80, advanced by Next +0x28); P_FINISH
// (Code += Code != 0) -- and then records the id when the called native
// (CalledNativeName) is AddNPCToEnemyList. Nothing else in the exe writes AYGameState_PVE
// m_numAliveEnemies (+0x1E58; the two writers are constructors), so the
// director derives it from these ids. GUESS: the server build's list
// semantics (removal on death, what else it fed) are unknown.
#define RVA_INT_PARM_EXEC_THUNK 0x742E90
#define RVA_FFRAME_STEP 0xD5D250
#define RVA_FFRAME_STEP_EXPLICIT_PROPERTY 0xD5D280
static tExecThunk g_origIntParmExecThunk = nullptr;
static volatile LONG g_hvcEnemyIds[256];
static volatile LONG g_hvcEnemyCount = 0;

// Havoc XP. AYGameMode_Havoc AddXPForGroup(int) (int thunk above) and
// AddXPWithContributerPlayer/Pawn(int, object) (thunk 0x740AF0, below) are
// compiled out like the wave loop, and nothing in the exe writes AYGameState
// _Havoc m_playerWaveXP (+0x201C) or m_totalXP (+0x2020) -- the only writer is
// the constructor 0x363680. The getters are plain loads: GetTotalXP 0x372730
// = +0x2020, GetPlayerWaveXP 0x371AC0 = +0x201C, GetWaveXP 0x372F60 = +0x2020
// - +0x2038 (+0x2038 has no writer at all; reads 0). Both fields are
// replicated (CPF_Net). Without this, GameMode_Havoc_BP's AddXPForGroup(750)
// at a wave clear left the client at 0 wave XP and 0 upgrade currency. GUESS: the original split between the two fields is
// unknown; every grant goes to both, and m_playerWaveXP restarts each wave.
#define OFF_HVC_GS_PLAYER_WAVE_XP 0x201C
#define OFF_HVC_GS_TOTAL_XP 0x2020
// Per-player spendable XP. The upgrade panel's XP counter and the purchase
// gate both read AYPlayerReplicationInfo_Havoc m_currentXP: 0x3FC7D0 (PC
// +0x3E0 -> PRI cast -> +0xA28), called by the activate path 0x448240 which
// compares it with the upgrade's cost before SendSelectedUpgrade. Field
// offsets from the property registration 0x958150..0x958963: m_currentXP
// +0xA28, m_currentContributedXP +0xA2C, m_lastWaveContributedXP +0xA30.
// DeductXP 0x3F34F0 (pri, xp) is real code (`sub [pri+0xA28], xp`); AddXP is
// compiled out (only its log format string "AddXP | Player %s | XP %i |
// Contributer %i" survives, no LEA to it), so grants write the field here.
// GUESS: Havoc is co-op and the GS XP is team XP, so every connected human
// gets the full grant; the contributor (if any) also gets it in
// m_currentContributedXP. The original split is unknown.
#define OFF_HVC_PRI_CURRENT_XP 0xA28
#define OFF_HVC_PRI_CONTRIBUTED_XP 0xA2C
#define RVA_HVC_PRI_DEDUCT_XP 0x3F34F0
static int HavocHumanPCs(uint8_t *gs, uint8_t **out, int max) {
  if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return 0;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return 0;
  int n = 0;
  for (int i = 0; i < count && n < max; ++i) {
    uint8_t *pri = arr[i];
    if (!IsReadable(pri, OFF_HVC_PRI_CONTRIBUTED_XP + 4))
      continue;
    uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
    if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
        !*(void **)(pc + OFF_PC_NETCONNECTION) || *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) != pri ||
        !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo_Havoc"))
      continue;
    out[n++] = pc;
  }
  return n;
}

// The PRI behind a contributor object (a pawn, a controller or a PRI).
static uint8_t *HavocContributorPri(void *obj) {
  uint8_t *o = (uint8_t *)obj;
  if (!IsReadable(o, sizeof(UObjectMin)))
    return nullptr;
  if (ClassChainContains((UObjectMin *)o, "Pawn"))
    o = IsReadable(o + OFF_PAWN_CONTROLLER, 8) ? *(uint8_t **)(o + OFF_PAWN_CONTROLLER) : nullptr;
  if (o && ClassChainContains((UObjectMin *)o, "Controller"))
    o = IsReadable(o + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(o + OFF_PC_PLAYER_STATE) : nullptr;
  return o && IsReadable(o, OFF_HVC_PRI_CONTRIBUTED_XP + 4) &&
                 ClassChainContains((UObjectMin *)o, "YPlayerReplicationInfo_Havoc") ? o : nullptr;
}

static void HavocAddXP(uint8_t *gm, int xp, const char *why, void *contributor = nullptr) {
  if (!IsReadable(gm + OFF_GM_GAMESTATE, 8))
    return;
  uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
  if (!IsReadable(gs + OFF_HVC_GS_TOTAL_XP, 4) || !ClassChainContains((UObjectMin *)gs, "YGameState_Havoc"))
    return;
  if (xp <= 0 || xp > 1000000)
    return;
  *(int32_t *)(gs + OFF_HVC_GS_PLAYER_WAVE_XP) += xp;
  *(int32_t *)(gs + OFF_HVC_GS_TOTAL_XP) += xp;
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(gs, pcs, 16);
  for (int i = 0; i < npc; ++i)
    *(int32_t *)(*(uint8_t **)(pcs[i] + OFF_PC_PLAYER_STATE) + OFF_HVC_PRI_CURRENT_XP) += xp;
  if (uint8_t *cpri = HavocContributorPri(contributor))
    *(int32_t *)(cpri + OFF_HVC_PRI_CONTRIBUTED_XP) += xp;
  static int s_logged = 0;
  if (s_logged++ < 40)
    Logf("havoc: %s(%d): wave xp %d, total xp %d, %d player(s) credited%s", why, xp,
         *(int32_t *)(gs + OFF_HVC_GS_PLAYER_WAVE_XP), *(int32_t *)(gs + OFF_HVC_GS_TOTAL_XP), npc,
         contributor ? " (+contributor)" : "");
}

// FFrame::Step for one parameter, as the generated exec thunks do it.
static void StepParm(uint8_t *stack, void *out) {
  if (*(void **)(stack + 0x20))
    ((void(__fastcall *)(void *, void *, void *))(g_base + RVA_FFRAME_STEP))(stack, *(void **)(stack + 0x18), out);
  else {
    uint8_t *prop = *(uint8_t **)(stack + 0x80);
    *(void **)(stack + 0x80) = *(void **)(prop + 0x28);
    ((void(__fastcall *)(void *, void *, void *))(g_base + RVA_FFRAME_STEP_EXPLICIT_PROPERTY))(stack, out, prop);
  }
}

// Exec thunk 0x740AF0: (int, object) -> bare `ret` 0x1AA9450; read both
// parameters the way it does (StepParm x2, P_FINISH), then act by callee.
#define RVA_INT_OBJ_PARM_EXEC_THUNK 0x740AF0
static tExecThunk g_origIntObjParmExecThunk = nullptr;
static void __fastcall HookIntObjParmExecThunk(void *ctx, uint8_t *stack, void *result) {
  const char *n = CalledNativeName(stack);
  int32_t v = 0;
  void *obj = nullptr;
  StepParm(stack, &v);
  StepParm(stack, &obj);
  if (*(uint8_t **)(stack + 0x20))
    ++*(uint8_t **)(stack + 0x20);
  if (!n)
    return;
  if (!strcmp(n, "AddXPWithContributerPlayer") || !strcmp(n, "AddXPWithContributerPawn")) {
    HavocAddXP((uint8_t *)ctx, v, n, obj);
    return;
  }
  static char s_seen[16][48];
  static int s_nseen = 0;
  for (int i = 0; i < s_nseen; ++i)
    if (!strcmp(s_seen[i], n))
      return;
  if (s_nseen < 16)
    snprintf(s_seen[s_nseen++], sizeof s_seen[0], "%s", n);
  Logf("havoc: BP called compiled-out native %s(%d, %s) on %s (first call)", n, v,
       obj ? ClassNameOf((UObjectMin *)obj) : "null", ClassNameOf(ctx));
}

// Ready-up. AYPlayerController_Havoc::ServerReadyUpPlayerForNextWave's exec
// thunk 0x772650 (no parameters; _Validate at vtable +0x1068, body at
// +0x1070) is unique to the RPC. The _Implementation is compiled out: PC
// vtable 0x2EF6678 +0x1070 (and ServerUnReadyPlayerForNextWave's, +0x1060) is
// the stub 0x15FBF00 `mov al, 1; ret`. The hook records the controller; the
// director ends upgrade selection early once every connected human has
// readied. GUESS: the original rule (all players? a vote?) is unknown.
//
// The player's own ready state is AYPlayerReplicationInfo_Havoc
// m_readyForNextWave (IsReadyForNextWave 0x401E50 = `return pri[0xA41]`),
// replicated with OnRep_ReadyForNextWaveChanged -> AYHUD::UpdateHavocUpgrade
// Panel (0x562E50), which greys the upgrades out (state 3) once the player is
// ready. Nothing wrote it, so the panel never showed a ready player. The game
// state's ClientUpdatePlayerReadyForNextWave(TArray<int32>) is still not sent:
// its client half only stores the list (+0x2028) and fires a BP event that no
// blueprint implements.
#define RVA_HVC_READY_UP_THUNK 0x772650
#define RVA_HVC_UNREADY_THUNK 0x774B40 // ServerUnReadyPlayerForNextWave exec thunk (78 B, unique)
#define OFF_HVC_PRI_READY 0xA41
static tExecThunk g_origHavocReadyUpThunk = nullptr;
static tExecThunk g_origHavocUnReadyThunk = nullptr;
static void *volatile g_hvcReady[16];
static volatile LONG g_hvcReadyCount = 0;

// Writes m_readyForNextWave on pc's Havoc PRI (offset by reflection, 0xA41
// from the getter as the fallback).
static void HavocSetReadyFlag(void *pc, bool ready) {
  uint8_t *p = (uint8_t *)pc;
  uint8_t *pri = IsReadable(p + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(p + OFF_PC_PLAYER_STATE) : nullptr;
  if (!pri || !IsReadable(pri, OFF_HVC_PRI_READY + 1) ||
      !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo_Havoc"))
    return;
  static int s_off = 0;
  if (!s_off) {
    int off = PropOffset((UObjectMin *)pri, "m_readyForNextWave");
    s_off = off > 0 ? off : OFF_HVC_PRI_READY;
    Logf("havoc: PRI m_readyForNextWave at +0x%X (reflection %d, getter 0x%X)", s_off, off, OFF_HVC_PRI_READY);
  }
  pri[s_off] = ready ? 1 : 0;
}

static void __fastcall HookHavocReadyUpThunk(void *ctx, uint8_t *stack, void *result) {
  g_origHavocReadyUpThunk(ctx, stack, result);
  HavocSetReadyFlag(ctx, true);
  LONG n = g_hvcReadyCount;
  for (LONG i = 0; i < n && i < 16; ++i)
    if (g_hvcReady[i] == ctx)
      return;
  if (n < 16) {
    g_hvcReady[n] = ctx;
    InterlockedIncrement(&g_hvcReadyCount);
  }
  Logf("havoc: ServerReadyUpPlayerForNextWave from %p %s (%ld ready)", ctx, ClassNameOf(ctx), g_hvcReadyCount);
}

static void __fastcall HookHavocUnReadyThunk(void *ctx, uint8_t *stack, void *result) {
  g_origHavocUnReadyThunk(ctx, stack, result);
  HavocSetReadyFlag(ctx, false);
  LONG n = g_hvcReadyCount;
  for (LONG i = 0; i < n && i < 16; ++i)
    if (g_hvcReady[i] == ctx) {
      g_hvcReady[i] = g_hvcReady[n - 1];
      InterlockedDecrement(&g_hvcReadyCount);
      break;
    }
  Logf("havoc: ServerUnReadyPlayerForNextWave from %p %s (%ld ready)", ctx, ClassNameOf(ctx), g_hvcReadyCount);
}

// Match ready-up (pre-match lineup toggle) is not handled, on purpose. In
// Havoc each client's card shows its own tick and the other players' X, and
// the lineup ends on its timer. AYPlayerController::ServerPlayerReadyUpForMatch
// (exec thunk 0x772380, body 0x592210) stores the bool at PC+0xC44 and calls gm
// vt+0x960(PC) only if gs vt+0x7D8 (0x39E3D0, `movzx eax, byte [gs+0x1C3C]`)
// is true. gs+0x1C3C is the reflected m_useWaveSpawning, copied from the game
// mode's m_useWaveSpawning (gm+0x899) by 0x379D60; both are 0 in
// GameMode_Havoc_BP. Stock game-mode data, not missing server state; forcing
// the flag would also switch the spawn rules it is named for.

// Connected humans (player controllers with a net connection), as PlayersTick
// counts them; -1 when the player array is unreadable.
static int HavocHumanCount(uint8_t *gs, int *readyOut) {
  *readyOut = 0;
  if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return -1;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return -1;
  int humans = 0;
  for (int i = 0; i < count; ++i) {
    uint8_t *pri = arr[i];
    if (!IsReadable(pri, OFF_ACTOR_OWNER + 8))
      continue;
    uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
    if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
        !*(void **)(pc + OFF_PC_NETCONNECTION))
      continue;
    ++humans;
    for (LONG j = 0; j < g_hvcReadyCount && j < 16; ++j)
      if (g_hvcReady[j] == pc) {
        ++*readyOut;
        break;
      }
  }
  return humans;
}

// ---------------------------------------------------------------------------
// Havoc upgrade offers. Server side of the between-wave upgrade panel, all of
// it compiled out of this build:
//  - offer: AYPlayerController_Havoc::ClientReceiveRandSelectedUpgrades
//    (TArray<FName>) -- its RPC wrapper 0x7463E0 has no callers. The client
//    side is intact: _Implementation 0x3F25F0 hands the names to
//    UYHavocProgressionComponent::StoreSelectedUpgradesReceivedFromServer
//    0x3AAAE0 (PC +0x1148, slots at comp +0x30) and the HUD's
//    PrepareUpgradesForUI 0x37B2D0 loads them for UI_HUD_HavocProgressionMenu.
//  - pick: the panel's ActivateSelectedUpgrade (0x448240) checks m_currentXP
//    >= the upgrade's cost, then SendSelectedUpgrade 0x405900 turns the FName
//    back into its slot (0x39B800) and calls ServerReceiveSelectedUpgradeIndex
//    (int), whose _Implementation 0x406040 only logs "Selected slot index is
//    %d" -- hooked below.
//  - apply: UYHavocProgressionComponent::AddNewBoost and
//    OnApplyBoostAndModifiersData (0x3A25C0) only log; the boost's m_feats go
//    onto the ship here with the game's own UYFeatsComponent::AddFeat (as the
//    Turbo TDM modifiers do), again on every respawned ship.
// Boost rows: data/datatables/Progression/Havoc/DN_HavocBoosts_DT.json (row
// name, m_feats, m_cost, m_weight, m_category), verbatim. Five rows' m_feats
// differ from their row name (typos in the table, kept). Feat definitions:
// DN_Feats_Havoc_Boosts_Shared_OTS_DT.
// GUESS: the selection rule is unknown. One boost per category (offensive /
// defensive / utility), weighted by m_weight (weight-0 rows never offered);
// each slot can be bought once per selection phase. Loadout (ship tier)
// upgrades from DN_HavocLoadouts_DT are NOT offered yet.
// NOT verified against a live client: the panel showing the offer, the
// purchase result, the feats replicating to the client's ship.
struct HavocBoost {
  const wchar_t *id, *feat;
  int cost, weight;
  char cat; // 'O' offensive, 'D' defensive, 'U' utility
};
static const HavocBoost kHavocBoosts[] = {
    {L"HVC_Boost_Def_HpInc_Large", L"HVC_Boost_Def_HpInc_Large", 1000, 2, 'D'},
    {L"HVC_Boost_Def_HpInc_Small", L"HVC_Boost_Def_HpInc_Small", 300, 2, 'D'},
    {L"HVC_Boost_Def_HpInc_Medium", L"HVC_Boost_Def_HpInc_Medium", 600, 5, 'D'},
    {L"HCV_Boost_Def_RegtimeDec_Medium", L"HVC_Boost_Def_HPRegtimeDec_Medium", 600, 5, 'D'},
    {L"HVC_Boost_Def_HPRegInc_Small", L"HVC_Boost_Def_HPRegInc_Small", 350, 2, 'D'},
    {L"HVC_Boost_Def_HPRegInc_Medium", L"HVC_Boost_Def_HPRegInc_Medium", 600, 5, 'D'},
    {L"HVC_Boost_Def_HPRegInc_Large", L"HVC_Boost_Def_HPRegInc_Large", 1000, 2, 'D'},
    {L"HVC_Boost_Def_ArInc_Small", L"HVC_Boost_Def_ArInc_Small", 350, 2, 'D'},
    {L"HVC_Boost_Def_ArInc_Medium", L"HVC_Boost_Def_ArInc_Medium", 600, 5, 'D'},
    {L"HVC_Boost_Def_ArInc_Large", L"HVC_Boost_Def_ArInc_Large", 1000, 2, 'D'},
    {L"HVC_Boost_DefArIncFr_Medium", L"HVC_Boost_Def_ArIncFr_Medium", 600, 0, 'D'},
    {L"HVC_Boost_Def_ArIncSid_Medium", L"HVC_Boost_Def_ArIncSid_Medium", 600, 0, 'D'},
    {L"HVC_Boost_Def_ArincBk_Medium", L"HVC_Boost_Def_ArIncBk_Medium", 600, 0, 'D'},
    {L"HVC_Boost_Def_ShieldEnDec_Medium", L"HVC_Boost_Def_ShieldEnDec_Medium", 600, 5, 'D'},
    {L"HVC_Boost_Off_DmgInc_Small", L"HVC_Boost_Off_DmgInc_Small", 350, 2, 'O'},
    {L"HVC_Boost_Off_DmgInc_Medium", L"HVC_Boost_Off_DmgInc_Medium", 600, 5, 'O'},
    {L"HVC_Boost_Off_DmgInc_Large", L"HVC_Boost_Off_DmgInc_Large", 1000, 2, 'O'},
    {L"HVC_Boost_Off_AbiInc_Large", L"HVC_Boost_Off_AbiInc_Large", 1000, 2, 'O'},
    {L"HVC_Boost_Off_AbiInc_Small", L"HVC_Boost_Off_AbiInc_Small", 350, 2, 'O'},
    {L"HVC_Boost_Off_AbiInc_Medium", L"HVC_Boost_Off_AbiInc_Medium", 600, 5, 'O'},
    {L"HVC_Boost_Off_RldTDec_Medium", L"HVC_Boost_Off_RldTDec_Medium", 600, 5, 'O'},
    {L"HVC_Boost_Off_WpnEnDec", L"HVC_Boost_Off_WpnEnDec", 600, 5, 'O'},
    {L"HVC_Boost_Off_WpnEnRelDec_Medium", L"HVC_Boost_Off_WpnEnRelDec_Medium", 600, 2, 'D'},
    {L"HVC_Boost_Def_ThrustEnArmInc_Medium", L"HVC_Boost_Def_ThrustEnArmInc_Medium", 600, 2, 'D'},
    {L"HVC_Boost_Util_EnInc_Large", L"HVC_Boost_Util_EnInc_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_EnInc_Medium", L"HVC_Boost_Util_EnInc_Medium", 600, 5, 'U'},
    {L"HVC_Boost_Util_EnInc_Small", L"HVC_Boost_Util_EnInc_Small", 350, 2, 'U'},
    {L"HVC_Boost_Util_SpdInc_Small", L"HVC_Boost_Util_SpdInc_Small", 350, 2, 'U'},
    {L"HVC_Boost_Util_SpdInc_Medium", L"HVC_Boost_Util_SpdInc_Medium", 600, 5, 'U'},
    {L"HVC_Boost_Util_SpdInc_Large", L"HVC_Boost_Util_SpdInc_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_SpdIncFwd_Large", L"HVC_Boost_Util_SpdIncFwd_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_SpdIncStr_Large", L"HVC_Boost_Util_SpdIncStr_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_SpdIncVert_Large", L"HVC_Boost_Util_SpdIncVert_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_SpdIncBk_Large", L"HVC_Boost_Util_SpdIncBk_Large", 1000, 2, 'U'},
    {L"HVC_Boost_Util_EnRegInc_Medium", L"HVC_Boost_Util_EnReginc_Medium", 600, 5, 'U'},
    {L"HCV_Boost_Util_EnThrustSpdInc_Medium", L"HVC_Boost_Util_EnThrustSpdInc_Medium", 600, 2, 'D'},
    {L"HVC_Boost_Util_AbiTDec_Medium", L"HVC_Boost_Util_AbiTDec_Medium", 600, 5, 'U'},
    {L"HVC_Boost_Util_ThrustEnDec", L"HVC_Boost_Util_ThrustEnDec", 600, 5, 'U'},
};
static const int kHavocBoostCount = (int)(sizeof kHavocBoosts / sizeof kHavocBoosts[0]);

struct HavocPlayer {
  void *pc;
  int offer[3];     // kHavocBoosts index, -1 = none / already bought
  int offerShip[3]; // kHavocShips index on a ship-upgrade wave, else -1
  FNameMin offerNames[3];
  int owned[128], nOwned;
  void *appliedPawn;
  int nApplied;
};
static HavocPlayer g_hvcPlayers[16];

static HavocPlayer *HavocPlayerFor(void *pc, bool create) {
  for (HavocPlayer &p : g_hvcPlayers)
    if (p.pc == pc)
      return &p;
  if (!create)
    return nullptr;
  for (HavocPlayer &p : g_hvcPlayers)
    if (!p.pc) {
      memset(&p, 0, sizeof p);
      p.pc = pc;
      p.offer[0] = p.offer[1] = p.offer[2] = -1;
      p.offerShip[0] = p.offerShip[1] = p.offerShip[2] = -1;
      return &p;
    }
  return nullptr;
}

// Calls a UFunction by name, letting `fill` write each parameter by its
// property class and offset; logs the parameter list the first few times.
typedef void (*tParmFill)(uint8_t *parms, const char *propClass, uint32_t off, void *ctx);
static bool CallFilled(void *obj, const wchar_t *name, tParmFill fill, void *ctx) {
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return false;
  FNameMin n = {};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, name, 1 /* FNAME_Add */);
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(obj, *(uint64_t *)&n);
  if (!fn || !IsReadable((uint8_t *)fn + 0x40, 8))
    return false;
  alignas(16) uint8_t parms[256] = {};
  char desc[160] = "";
  int o = 0;
  UObjectMin *pp = *(UObjectMin **)((uint8_t *)fn + 0x38);
  for (int j = 0; pp && j < 8 && IsReadable(pp, 0x58); ++j) {
    uint32_t off = *(uint32_t *)((uint8_t *)pp + 0x50);
    const char *pc = ClassNameOf(pp);
    if (fill && off < sizeof parms - 16)
      fill(parms, pc, off, ctx);
    const char *pn = NameText(pp->Name);
    o += snprintf(desc + o, sizeof desc - o > 0 ? sizeof desc - o : 0, " %s:%s@%x", pn ? pn : "?", pc, off);
    pp = *(UObjectMin **)((uint8_t *)pp + 0x28);
  }
  void **vt = *(void ***)obj;
  ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(obj, fn, parms);
  static int s_logged = 0;
  if (s_logged++ < 12)
    Logf("havoc: called %ls on %s; parms%s", name, ClassNameOf(obj), desc[0] ? desc : " (none)");
  return true;
}

static void FillNameArray(uint8_t *parms, const char *pc, uint32_t off, void *ctx) {
  if (!strcmp(pc, "ArrayProperty")) {
    HavocPlayer *p = (HavocPlayer *)ctx;
    *(void **)(parms + off) = p->offerNames;
    *(int32_t *)(parms + off + 8) = 3;
    *(int32_t *)(parms + off + 12) = 3;
  }
}
// ClientReceiveBoostPurchaseResult(FName purchasedBoostID @0, bool isSuccessful
// @8); parameter list read at runtime.
struct HavocPurchaseResult { FNameMin id; uint8_t ok; };
static void FillPurchaseResult(uint8_t *parms, const char *pc, uint32_t off, void *ctx) {
  HavocPurchaseResult *r = (HavocPurchaseResult *)ctx;
  if (!strcmp(pc, "NameProperty"))
    memcpy(parms + off, &r->id, sizeof r->id);
  else if (!strcmp(pc, "BoolProperty"))
    parms[off] = r->ok;
}

static int HavocPickBoost(char cat) {
  static uint32_t s_rng = 0;
  if (!s_rng)
    s_rng = GetTickCount() | 1;
  int total = 0;
  for (const HavocBoost &b : kHavocBoosts)
    if (b.cat == cat)
      total += b.weight;
  if (total <= 0)
    return -1;
  s_rng ^= s_rng << 13, s_rng ^= s_rng >> 17, s_rng ^= s_rng << 5;
  int r = (int)(s_rng % (uint32_t)total);
  for (int i = 0; i < kHavocBoostCount; ++i)
    if (kHavocBoosts[i].cat == cat && (r -= kHavocBoosts[i].weight) < 0)
      return i;
  return -1;
}

// On entering UpgradeSelection: a fresh offer for every connected human.
static uint32_t HavocRand();
// ---------------------------------------------------------------------------
// Havoc ship tier upgrades (stage 3, 2026-10-19; dn_host_no_havoc_ship_upgrades
// .txt turns them off).
//
// Offer. AYGameState_Havoc::PrepareUpgradesForUI (0x37B2D0) asks the data
// manager IsWaveWithLoadoutUpgrades(m_currentWaveIndex) (0x3A0830: the wave is
// one of the loadout rows' m_waveAppearances -- 3, 6, 12); on such a wave it
// reads every offered name as a DN_HavocLoadouts_DT ROW (GetLoadoutByID
// 0x39A1B0) instead of a boost, and shows the ship. The cost the panel checks
// (upgrade data +0x1A8, ActivateSelectedUpgrade 0x448240) is filled from
// m_cost for a boost and left 0 for a ship: a ship upgrade costs no XP.
// GUESS: one ship per category (offensive / defensive / utility) from the rows
// that appear on this wave, the slot of the player's own line holding its next
// tier (m_loadoutItemIDNextTier of the row whose item id is the active
// loadout's m_precastLoadoutID).
//
// Swap. AYPlayerController::SpawnPlayer (0x5998A0) has a Havoc path: with the
// last pawn weak pointer (PC +0xBB0) valid and PC +0xCA0 clear, it spawns the
// ACTIVE loadout (loadout manager *(*(PC+0x958)+0x28), +0x208) at that pawn's
// transform and destroys it ("GameState is Havoc. Respawn location should be
// the last known pawn position before it get's destroyed!"). Its own caller
// (ServerSpawnNearActorPostLoadPawnWork 0x592C40) sets the pending flag PC
// +0xB88 first. So the pick: register the ship's loadout with the player's
// manager (its class from ItemIDRegister, as the precasts are), activate it
// (ActivateLoadout 0x336C90), point +0xBB0 at the current ship, set +0xB88,
// call SpawnPlayer. Boosts and modifiers follow onto the new ship (their
// per-pawn bookkeeping sees a new pawn).
struct HavocShip {
  const wchar_t *row;
  int itemId, nextTierId, wave;
  char cat; // 'O' offensive, 'D' defensive, 'U' utility
  const char *asset;
  const wchar_t *path;
};
// DN_HavocLoadouts_DT, verbatim (generated 2026-10-19), with each m_loadoutItemID's
// asset from ItemIDRegister: row, item id, next-tier item id, m_waveAppearances
// (0 = "none", the starting T2 ships), category, asset name, class path.
static const HavocShip kHavocShips[] = {
    {L"HVCDEFDN_M(T2)", 33489354, 33489355, 0, 'D', "VH_HVC_DEF_DreadM_Loadout_T2_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadM_Loadout_T2_BP.VH_HVC_DEF_DreadM_Loadout_T2_BP_C"},
    {L"HVCDEFSU_M(T2)", 33489363, 33489364, 0, 'D', "VH_HVC_DEF_SupportM_Loadout_T2_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportM_Loadout_T2_BP.VH_HVC_DEF_SupportM_Loadout_T2_BP_C"},
    {L"HVCUTIAS_M(T2)", 33489370, 33489367, 0, 'U', "VH_HVC_UTI_AssaultM_Loadout_T2_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_AssaultM_Loadout_T2_BP.VH_HVC_UTI_AssaultM_Loadout_T2_BP_C"},
    {L"HVCOFFSC_L(T2)", 33489386, 33489387, 0, 'O', "VH_HVC_OFF_ScoutL_Loadout_T2_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutL_Loadout_T2_BP.VH_HVC_OFF_ScoutL_Loadout_T2_BP_C"},
    {L"HVCOFFSN_M(T2)", 33489394, 33489395, 0, 'O', "VH_HVC_OFF_SniperM_Loadout_T2_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperM_Loadout_T2_BP.VH_HVC_OFF_SniperM_Loadout_T2_BP_C"},
    {L"HVCDEFAS_H(T3)", 33489432, 33489349, 3, 'D', "VH_HVC_DEF_AssaultH_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultH_Loadout_T3_BP.VH_HVC_DEF_AssaultH_Loadout_T3_BP_C"},
    {L"HVCDEFDN_M(T3)", 33489355, 33489356, 3, 'D', "VH_HVC_DEF_DreadM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadM_Loadout_T3_BP.VH_HVC_DEF_DreadM_Loadout_T3_BP_C"},
    {L"HVCDEFSU_M(T3)", 33489364, 33489365, 3, 'D', "VH_HVC_DEF_SupportM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportM_Loadout_T3_BP.VH_HVC_DEF_SupportM_Loadout_T3_BP_C"},
    {L"HVCUTIAS_M(T3)", 33489367, 33489368, 3, 'U', "VH_HVC_UTI_AssaultM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_AssaultM_Loadout_T3_BP.VH_HVC_UTI_AssaultM_Loadout_T3_BP_C"},
    {L"HVCUTISU_L(T3)", 33489374, 33489371, 3, 'U', "VH_HVC_UTI_SupportL_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SupportL_Loadout_T3_BP.VH_HVC_UTI_SupportL_Loadout_T3_BP_C"},
    {L"HVCUTISN_L(T3)", 33489382, 33489381, 3, 'U', "VH_HVC_UTI_SniperL_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SniperL_Loadout_T3_BP.VH_HVC_UTI_SniperL_Loadout_T3_BP_C"},
    {L"HVCUTISC_H(T3)", 33489383, 33489384, 3, 'U', "VH_HVC_UTI_ScoutH_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_ScoutH_Loadout_T3_BP.VH_HVC_UTI_ScoutH_Loadout_T3_BP_C"},
    {L"HVCOFFSC_L(T3)", 33489387, 33489388, 3, 'O', "VH_HVC_OFF_ScoutL_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutL_Loadout_T3_BP.VH_HVC_OFF_ScoutL_Loadout_T3_BP_C"},
    {L"HVCOFFSC_M(T3)", 33489390, 33489391, 3, 'O', "VH_HVC_OFF_ScoutM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutM_Loadout_T3_BP.VH_HVC_OFF_ScoutM_Loadout_T3_BP_C"},
    {L"HVCOFFSN_M(T3)", 33489395, 33489396, 3, 'O', "VH_HVC_OFF_SniperM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperM_Loadout_T3_BP.VH_HVC_OFF_SniperM_Loadout_T3_BP_C"},
    {L"HVCOFFDN_L(T3)", 33489404, 33489403, 3, 'O', "VH_HVC_OFF_DreadL_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_DreadL_Loadout_T3_BP.VH_HVC_OFF_DreadL_Loadout_T3_BP_C"},
    {L"HVCDEFAS_H(T4)", 33489349, 33489350, 6, 'D', "VH_HVC_DEF_AssaultH_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultH_Loadout_T4_BP.VH_HVC_DEF_AssaultH_Loadout_T4_BP_C"},
    {L"HVCDEFAS_M(T3)", 33489351, 33489352, 3, 'D', "VH_HVC_DEF_AssaultM_Loadout_T3_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultM_Loadout_T3_BP.VH_HVC_DEF_AssaultM_Loadout_T3_BP_C"},
    {L"HVCDEFAS_M(T4)", 33489352, 33489353, 6, 'D', "VH_HVC_DEF_AssaultM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultM_Loadout_T4_BP.VH_HVC_DEF_AssaultM_Loadout_T4_BP_C"},
    {L"HVCDEFDN_M(T4)", 33489356, 33489357, 6, 'D', "VH_HVC_DEF_DreadM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadM_Loadout_T4_BP.VH_HVC_DEF_DreadM_Loadout_T4_BP_C"},
    {L"HVCDEFDN_H(T4)", 33489358, 33489359, 6, 'D', "VH_HVC_DEF_DreadH_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadH_Loadout_T4_BP.VH_HVC_DEF_DreadH_Loadout_T4_BP_C"},
    {L"HVCDEFSU_H(T4)", 33489361, 33489362, 6, 'D', "VH_HVC_DEF_SupportH_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportH_Loadout_T4_BP.VH_HVC_DEF_SupportH_Loadout_T4_BP_C"},
    {L"HVCDEFSU_M(T4)", 33489365, 33489366, 6, 'D', "VH_HVC_DEF_SupportM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportM_Loadout_T4_BP.VH_HVC_DEF_SupportM_Loadout_T4_BP_C"},
    {L"HVCUTIAS_M(T4)", 33489368, 33489369, 6, 'U', "VH_HVC_UTI_AssaultM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_AssaultM_Loadout_T4_BP.VH_HVC_UTI_AssaultM_Loadout_T4_BP_C"},
    {L"HVCUTISU_L(T4)", 33489371, 33489372, 6, 'U', "VH_HVC_UTI_SupportL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SupportL_Loadout_T4_BP.VH_HVC_UTI_SupportL_Loadout_T4_BP_C"},
    {L"HVCUTIDN_L(T4)", 33489378, 33489379, 6, 'U', "VH_HVC_UTI_DreadL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_DreadL_Loadout_T4_BP.VH_HVC_UTI_DreadL_Loadout_T4_BP_C"},
    {L"HVCUTISN_L(T4)", 33489381, 33489380, 6, 'U', "VH_HVC_UTI_SniperL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SniperL_Loadout_T4_BP.VH_HVC_UTI_SniperL_Loadout_T4_BP_C"},
    {L"HVCUTISC_H(T4)", 33489384, 33489385, 6, 'U', "VH_HVC_UTI_ScoutH_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_ScoutH_Loadout_T4_BP.VH_HVC_UTI_ScoutH_Loadout_T4_BP_C"},
    {L"HVCOFFSC_L(T4)", 33489388, 33489389, 6, 'O', "VH_HVC_OFF_ScoutL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutL_Loadout_T4_BP.VH_HVC_OFF_ScoutL_Loadout_T4_BP_C"},
    {L"HVCOFFSC_M(T4)", 33489391, 33489392, 6, 'O', "VH_HVC_OFF_ScoutM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutM_Loadout_T4_BP.VH_HVC_OFF_ScoutM_Loadout_T4_BP_C"},
    {L"HVCOFFSN_M(T4)", 33489396, 33489397, 6, 'O', "VH_HVC_OFF_SniperM_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperM_Loadout_T4_BP.VH_HVC_OFF_SniperM_Loadout_T4_BP_C"},
    {L"HVCOFFSN_H(T4)", 33489398, 33489399, 6, 'O', "VH_HVC_OFF_SniperH_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperH_Loadout_T4_BP.VH_HVC_OFF_SniperH_Loadout_T4_BP_C"},
    {L"HVCOFFAS_L(T4)", 33489401, 33489402, 6, 'O', "VH_HVC_OFF_AssaultL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_AssaultL_Loadout_T4_BP.VH_HVC_OFF_AssaultL_Loadout_T4_BP_C"},
    {L"HVCOFFDN_L(T4)", 33489403, 33489405, 6, 'O', "VH_HVC_OFF_DreadL_Loadout_T4_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_DreadL_Loadout_T4_BP.VH_HVC_OFF_DreadL_Loadout_T4_BP_C"},
    {L"HVCOFFAS_L(T5)", 33489402, 33489402, 12, 'O', "VH_HVC_OFF_AssaultL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_AssaultL_Loadout_T5_BP.VH_HVC_OFF_AssaultL_Loadout_T5_BP_C"},
    {L"HVCOFFDN_L(T5)", 33489405, 33489405, 12, 'O', "VH_HVC_OFF_DreadL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_DreadL_Loadout_T5_BP.VH_HVC_OFF_DreadL_Loadout_T5_BP_C"},
    {L"HVCDEFAS_H(T5)", 33489350, 33489350, 12, 'D', "VH_HVC_DEF_AssaultH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultH_Loadout_T5_BP.VH_HVC_DEF_AssaultH_Loadout_T5_BP_C"},
    {L"HVCDEFAS_M(T5)", 33489353, 33489353, 12, 'D', "VH_HVC_DEF_AssaultM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_AssaultM_Loadout_T5_BP.VH_HVC_DEF_AssaultM_Loadout_T5_BP_C"},
    {L"HVCDEFDN_M(T5)", 33489357, 33489357, 12, 'D', "VH_HVC_DEF_DreadM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadM_Loadout_T5_BP.VH_HVC_DEF_DreadM_Loadout_T5_BP_C"},
    {L"HVCDEFDN_H(T5)", 33489359, 33489359, 12, 'D', "VH_HVC_DEF_DreadH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_DreadH_Loadout_T5_BP.VH_HVC_DEF_DreadH_Loadout_T5_BP_C"},
    {L"HVCOFFSN_H(T5)", 33489399, 33489399, 12, 'O', "VH_HVC_OFF_SniperH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperH_Loadout_T5_BP.VH_HVC_OFF_SniperH_Loadout_T5_BP_C"},
    {L"HVCDEFSN_H(T5)", 33489360, 33489360, 12, 'D', "VH_HVC_DEF_SniperH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SniperH_Loadout_T5_BP.VH_HVC_DEF_SniperH_Loadout_T5_BP_C"},
    {L"HVCDEFSU_H(T5)", 33489362, 33489362, 12, 'D', "VH_HVC_DEF_SupportH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportH_Loadout_T5_BP.VH_HVC_DEF_SupportH_Loadout_T5_BP_C"},
    {L"HVCDEFSU_M(T5)", 33489366, 33489366, 12, 'D', "VH_HVC_DEF_SupportM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_DEF_SupportM_Loadout_T5_BP.VH_HVC_DEF_SupportM_Loadout_T5_BP_C"},
    {L"HVCUTIAS_M(T5)", 33489369, 33489369, 12, 'U', "VH_HVC_UTI_AssaultM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_AssaultM_Loadout_T5_BP.VH_HVC_UTI_AssaultM_Loadout_T5_BP_C"},
    {L"HVCUTISU_L(T5)", 33489372, 33489372, 12, 'U', "VH_HVC_UTI_SupportL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SupportL_Loadout_T5_BP.VH_HVC_UTI_SupportL_Loadout_T5_BP_C"},
    {L"HVCUTIDN_M(T5)", 33489373, 33489373, 12, 'U', "VH_HVC_UTI_DreadM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_DreadM_Loadout_T5_BP.VH_HVC_UTI_DreadM_Loadout_T5_BP_C"},
    {L"HVCOFFSN_M(T5)", 33489397, 33489397, 12, 'O', "VH_HVC_OFF_SniperM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_SniperM_Loadout_T5_BP.VH_HVC_OFF_SniperM_Loadout_T5_BP_C"},
    {L"HVCUTIDN_L(T5)", 33489379, 33489379, 12, 'U', "VH_HVC_UTI_DreadL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_DreadL_Loadout_T5_BP.VH_HVC_UTI_DreadL_Loadout_T5_BP_C"},
    {L"HVCUTISN_L(T5)", 33489380, 33489380, 12, 'U', "VH_HVC_UTI_SniperL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_SniperL_Loadout_T5_BP.VH_HVC_UTI_SniperL_Loadout_T5_BP_C"},
    {L"HVCUTISC_H(T5)", 33489385, 33489385, 12, 'U', "VH_HVC_UTI_ScoutH_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_UTI_ScoutH_Loadout_T5_BP.VH_HVC_UTI_ScoutH_Loadout_T5_BP_C"},
    {L"HVCOFFSC_L(T5)", 33489389, 33489389, 12, 'O', "VH_HVC_OFF_ScoutL_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutL_Loadout_T5_BP.VH_HVC_OFF_ScoutL_Loadout_T5_BP_C"},
    {L"HVCOFFSC_M(T5)", 33489392, 33489392, 12, 'O', "VH_HVC_OFF_ScoutM_Loadout_T5_BP", L"/Game/Generic/Loadouts/Precast/Havoc/VH_HVC_OFF_ScoutM_Loadout_T5_BP.VH_HVC_OFF_ScoutM_Loadout_T5_BP_C"},
};
static const int kHavocShipCount = (int)(sizeof kHavocShips / sizeof kHavocShips[0]);
#define RVA_SPAWN_PLAYER 0x5998A0       // AYPlayerController::SpawnPlayer(pc)
#define RVA_WEAK_PTR_SET 0xD64B60       // TWeakObjectPtr = obj (index +0xC, serial)
#define OFF_PC_LOADOUT_HOLDER 0x958     // -> +0x28 the loadout manager (0x5B7A60)
#define OFF_PC_SPAWN_PENDING 0xB88      // byte; SpawnPlayer clears it
#define OFF_PC_LAST_PAWN 0xBB0          // TWeakObjectPtr<YPawn>
#define OFF_PC_NO_INPLACE_SPAWN 0xCA0   // byte; set -> no spawn at the last pawn
typedef void(__fastcall *tSpawnPlayer)(void *pc);
typedef void(__fastcall *tWeakSet)(void *weak, void *obj);

static bool HavocIsShipWave(int wave) {
  for (const HavocShip &s : kHavocShips)
    if (s.wave > 0 && s.wave == wave)
      return true;
  return false;
}
static int HavocShipByItem(int itemId) {
  for (int i = 0; i < kHavocShipCount; ++i)
    if (kHavocShips[i].itemId == itemId)
      return i;
  return -1;
}
static void *HavocLoadoutManager(void *pc) {
  uint8_t *h = IsReadable((uint8_t *)pc + OFF_PC_LOADOUT_HOLDER, 8) ? *(uint8_t **)((uint8_t *)pc + OFF_PC_LOADOUT_HOLDER) : nullptr;
  return h && IsReadable(h + 0x28, 8) ? *(void **)(h + 0x28) : nullptr;
}
// The kHavocShips row of the active loadout, or -1. By its
// m_precastLoadoutID when set; else by its loadout id FName (+0xB0), which on
// these classes is the default object's name, "Default__<asset>_C" (smoke
// host 2026-10-19: every Havoc CDO has m_precastLoadoutID 0 and that FName);
// else by its class name.
static int HavocCurrentShipRow(void *pc) {
  uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pc);
  uint8_t *lo = mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(uint8_t **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
  if (!lo || !IsReadable(lo, 0xB8))
    return -1;
  int off = PropOffset((UObjectMin *)lo, "m_precastLoadoutID");
  int id = off > 0 && IsReadable(lo + off, 4) ? *(int32_t *)(lo + off) : 0;
  int row = id > 0 ? HavocShipByItem(id) : -1;
  if (row >= 0)
    return row;
  const char *fname = NameText(*(FNameMin *)(lo + 0xB0));
  const char *cls = ClassNameOf(lo);
  char want[160];
  for (int i = 0; i < kHavocShipCount; ++i) {
    _snprintf_s(want, sizeof want, _TRUNCATE, "Default__%s_C", kHavocShips[i].asset);
    if (fname && !strcmp(fname, want))
      return i;
    if (cls && !strcmp(cls, want + 9))
      return i;
  }
  static int s_logged = 0;
  if (s_logged++ < 4)
    Logf("havoc: active loadout %p not a Havoc ship (precast id %d, id FName %s, class %s)", lo, id, fname ? fname : "?",
         cls ? cls : "?");
  return -1;
}
static int HavocCurrentShipItem(void *pc) {
  int row = HavocCurrentShipRow(pc);
  return row >= 0 ? kHavocShips[row].itemId : -1;
}
// One ship of the category from the rows appearing on this wave; `prefer`
// wins when it is one of them.
static int HavocPickShip(char cat, int wave, int prefer) {
  if (prefer >= 0 && kHavocShips[prefer].cat == cat && kHavocShips[prefer].wave == wave)
    return prefer;
  int n = 0;
  for (const HavocShip &s : kHavocShips)
    if (s.cat == cat && s.wave == wave)
      ++n;
  if (!n)
    return -1;
  int r = (int)(HavocRand() % (uint32_t)n);
  for (int i = 0; i < kHavocShipCount; ++i)
    if (kHavocShips[i].cat == cat && kHavocShips[i].wave == wave && r-- == 0)
      return i;
  return -1;
}

// Smoke test (dn_host_havoc_smoke.txt): every ship class loads, and its
// default object's loadout id FName is "Default__<asset>_C".
static void HavocVerifyShipClasses() {
  int ok = 0, bad = 0;
  for (const HavocShip &s : kHavocShips) {
    PrecastPath pp = {s.asset, s.path};
    UObjectMin *cdo = ResolvePrecastByName(&pp);
    const char *fname = cdo && IsReadable((uint8_t *)cdo + 0xB0, 8) ? NameText(*(FNameMin *)((uint8_t *)cdo + 0xB0)) : nullptr;
    char want[160];
    _snprintf_s(want, sizeof want, _TRUNCATE, "Default__%s_C", s.asset);
    if (cdo && fname && !strcmp(fname, want))
      ++ok;
    else {
      ++bad;
      Logf("havoc: ship class %s -> cdo %p, id FName %s (want %s)", s.asset, cdo, fname ? fname : "?", want);
    }
  }
  Logf("havoc: ship classes checked: %d OK, %d wrong or missing", ok, bad);
}

static bool HavocSwapShip(void *pc, int row) {
  const HavocShip &s = kHavocShips[row];
  void *mgr = HavocLoadoutManager(pc);
  if (!mgr) {
    Logf("havoc: ship upgrade %ls for %p -- no loadout manager", s.row, pc);
    return false;
  }
  PrecastPath pp = {s.asset, s.path};
  UObjectMin *cdo = ResolvePrecastByName(&pp);
  if (!cdo || !IsReadable((uint8_t *)cdo + 0xB8, 8)) {
    Logf("havoc: ship upgrade %ls -- class %ls did not load", s.row, s.path);
    return false;
  }
  void *loadout = g_origFindLoadoutByID ? g_origFindLoadoutByID(mgr, (void **)((uint8_t *)cdo + 0xB0), 0) : nullptr;
  if (!loadout) {
    bool added = AddLoadoutGuarded(mgr, cdo);
    loadout = g_origFindLoadoutByID ? g_origFindLoadoutByID(mgr, (void **)((uint8_t *)cdo + 0xB0), 0) : nullptr;
    Logf("havoc: ship upgrade %ls -- registered %s with manager %p -> %s, found %p", s.row, s.asset, mgr,
         added ? "ok" : "EXCEPTION", loadout);
  }
  if (!loadout)
    return false;
  uint8_t *p = (uint8_t *)pc;
  void *pawn = IsReadable(p + OFF_CONTROLLER_PAWN, 8) ? *(void **)(p + OFF_CONTROLLER_PAWN) : nullptr;
  int before = HavocCurrentShipItem(pc);
  __try {
    ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, loadout, 1);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("havoc: ship upgrade %ls -- EXCEPTION in ActivateLoadout", s.row);
    return false;
  }
  int after = HavocCurrentShipItem(pc);
  if (!pawn) {
    Logf("havoc: ship upgrade %ls for %p -- active loadout %d -> %d; no ship now, the next spawn uses it", s.row, pc,
         before, after);
    return after == s.itemId;
  }
  uint8_t noInPlace = p[OFF_PC_NO_INPLACE_SPAWN];
  __try {
    ((tWeakSet)(g_base + RVA_WEAK_PTR_SET))(p + OFF_PC_LAST_PAWN, pawn);
    p[OFF_PC_SPAWN_PENDING] = 1;
    ((tSpawnPlayer)(g_base + RVA_SPAWN_PLAYER))(pc);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("havoc: ship upgrade %ls -- EXCEPTION in SpawnPlayer", s.row);
    return false;
  }
  void *now = IsReadable(p + OFF_CONTROLLER_PAWN, 8) ? *(void **)(p + OFF_CONTROLLER_PAWN) : nullptr;
  Logf("havoc: ship upgrade %ls (%s) for %p -- active loadout %d -> %d, ship %p %s -> %p %s (pending %u, no-in-place %u)",
       s.row, s.asset, pc, before, after, pawn, ClassNameOf(pawn), now, now ? ClassNameOf(now) : "-",
       p[OFF_PC_SPAWN_PENDING], noInPlace);
  return after == s.itemId && now && now != pawn;
}

static void HavocOfferUpgrades(uint8_t *gs) {
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(gs, pcs, 16);
  for (int i = 0; i < npc; ++i) {
    HavocPlayer *p = HavocPlayerFor(pcs[i], true);
    if (!p)
      continue;
    static const char kCats[3] = {'O', 'D', 'U'};
    int wave = *(int32_t *)(gs + OFF_HVC_GS_WAVE_INDEX);
    bool ships = HavocIsShipWave(wave);
    int cur = ships ? HavocShipByItem(HavocCurrentShipItem(pcs[i])) : -1;
    int next = cur >= 0 ? HavocShipByItem(kHavocShips[cur].nextTierId) : -1;
    for (int k = 0; k < 3; ++k) {
      p->offer[k] = ships ? -1 : HavocPickBoost(kCats[k]);
      p->offerShip[k] = ships ? HavocPickShip(kCats[k], wave, next) : -1;
      p->offerNames[k] = {};
      const wchar_t *nm = p->offer[k] >= 0 ? kHavocBoosts[p->offer[k]].id
                          : p->offerShip[k] >= 0 ? kHavocShips[p->offerShip[k]].row : nullptr;
      if (nm)
        ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&p->offerNames[k], nm, 1);
    }
    bool ok = CallFilled(pcs[i], L"ClientReceiveRandSelectedUpgrades", FillNameArray, p);
    uint8_t *pri = *(uint8_t **)(pcs[i] + OFF_PC_PLAYER_STATE);
    if (ships) {
      Logf("havoc: wave %d is a ship-upgrade wave -- offered %ls / %ls / %ls to %p (now %ls, next tier %ls)%s", wave,
           p->offerShip[0] >= 0 ? kHavocShips[p->offerShip[0]].row : L"-",
           p->offerShip[1] >= 0 ? kHavocShips[p->offerShip[1]].row : L"-",
           p->offerShip[2] >= 0 ? kHavocShips[p->offerShip[2]].row : L"-", pcs[i],
           cur >= 0 ? kHavocShips[cur].row : L"unknown", next >= 0 ? kHavocShips[next].row : L"-", ok ? "" : " -- RPC NOT FOUND");
      continue;
    }
    Logf("havoc: offered %ls / %ls / %ls to %p (xp %d)%s", p->offer[0] >= 0 ? kHavocBoosts[p->offer[0]].id : L"-",
         p->offer[1] >= 0 ? kHavocBoosts[p->offer[1]].id : L"-", p->offer[2] >= 0 ? kHavocBoosts[p->offer[2]].id : L"-",
         pcs[i], *(int32_t *)(pri + OFF_HVC_PRI_CURRENT_XP), ok ? "" : " -- RPC NOT FOUND");
  }
}

#define RVA_HVC_SERVER_SELECTED_UPGRADE_IMPL 0x406040
typedef void(__fastcall *tHvcSelectedUpgrade)(void *pc, int32_t slot);
static tHvcSelectedUpgrade g_origHvcSelectedUpgrade = nullptr;
static void __fastcall HookHvcSelectedUpgrade(void *pc, int32_t slot) {
  g_origHvcSelectedUpgrade(pc, slot);
  HavocPlayer *p = HavocPlayerFor(pc, false);
  uint8_t *pri = IsReadable((uint8_t *)pc + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)((uint8_t *)pc + OFF_PC_PLAYER_STATE) : nullptr;
  int b = p && slot >= 0 && slot < 3 ? p->offer[slot] : -1;
  int ship = p && slot >= 0 && slot < 3 ? p->offerShip[slot] : -1;
  if (ship >= 0) {
    // A ship costs no XP (see HavocSwapShip); one ship per upgrade phase.
    bool swapped = HavocSwapShip(pc, ship);
    if (swapped)
      p->offerShip[0] = p->offerShip[1] = p->offerShip[2] = -1;
    Logf("havoc: %p picked slot %d (ship %ls) -> %s", pc, slot, kHavocShips[ship].row, swapped ? "swapped" : "FAILED");
    HavocPurchaseResult r = {};
    r.ok = swapped ? 1 : 0;
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&r.id, kHavocShips[ship].row, 1);
    CallFilled(pc, L"ClientReceiveBoostPurchaseResult", FillPurchaseResult, &r);
    return;
  }
  uint8_t ok = 0;
  int xp = -1;
  if (b >= 0 && pri && IsReadable(pri, OFF_HVC_PRI_CONTRIBUTED_XP + 4) &&
      ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo_Havoc")) {
    xp = *(int32_t *)(pri + OFF_HVC_PRI_CURRENT_XP);
    if (xp >= kHavocBoosts[b].cost && p->nOwned < (int)(sizeof p->owned / sizeof p->owned[0])) {
      ((void(__fastcall *)(void *, int32_t))(g_base + RVA_HVC_PRI_DEDUCT_XP))(pri, kHavocBoosts[b].cost);
      p->owned[p->nOwned++] = b;
      p->offer[slot] = -1;
      ok = 1;
    }
  }
  Logf("havoc: %p picked slot %d (%ls, cost %d) with xp %d -> %s", pc, slot, b >= 0 ? kHavocBoosts[b].id : L"none",
       b >= 0 ? kHavocBoosts[b].cost : 0, xp, ok ? "bought" : "refused");
  // AYPlayerReplicationInfo_Havoc::ClientXPDeducted ("Update upgrades panel",
  // 0x4030F2) is NOT a reflected UFunction: FindFunctionChecked on it kills
  // the host ("Failed to find function ClientXPDeducted in
  // YPlayerReplicationInfo_Havoc"). m_currentXP replicates by itself.
  HavocPurchaseResult r = {};
  r.ok = ok;
  if (b >= 0)
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&r.id, kHavocBoosts[b].id, 1);
  CallFilled(pc, L"ClientReceiveBoostPurchaseResult", FillPurchaseResult, &r);
}

// Feats components by ship, recorded at UYFeatsComponent begin-play.
// modGen/modsOn/permApplied: the Havoc wave and permanent enemy modifiers
// already on this ship (HavocApplyModifiers). 256 slots: every wave enemy
// has a feats component too.
struct FeatsByPawn {
  void *pawn, *comp;
  LONG modGen;
  int modsOn[2];
  int permApplied;
};
static FeatsByPawn g_featsByPawn[256];
static bool ShipInPlay(void *pawn);
static void RecordFeatsComp(void *pawn, void *comp) {
  int freeAt = -1;
  for (int i = 0; i < 256; ++i) {
    if (g_featsByPawn[i].pawn == pawn) {
      if (g_featsByPawn[i].comp != comp)
        g_featsByPawn[i] = {pawn, comp, -1, {-1, -1}, 0};
      return;
    }
    if (freeAt < 0 && !IsReadable(g_featsByPawn[i].comp, OFF_COMPONENT_OWNER + 8))
      freeAt = i;
  }
  // Full after 256 ships, which a long Havoc run passes (waves 13+ field 26-49
  // ships each): a destroyed ship's memory mostly stays readable, so no slot looked
  // free and the round-robin took living ships' slots too -- a player would keep
  // a wave modifier past its wave and get no newly bought boost. Take a gone
  // ship's slot instead; from the cursor, so a ship recorded just now and not
  // yet on the ship list is the last to be considered.
  static int s_next = 0;
  if (freeAt < 0) {
    for (int k = 0; k < 256 && freeAt < 0; ++k)
      if (!ShipInPlay(g_featsByPawn[(s_next + k) % 256].pawn))
        freeAt = (s_next + k) % 256;
    static bool s_logged = false;
    if (!s_logged) {
      s_logged = true;
      Logf("feats: table of 256 ships full -- %s", freeAt >= 0 ? "reusing the slots of destroyed ships"
                                                               : "256 ships in play, overwriting one");
    }
    if (freeAt < 0)
      freeAt = s_next;
    s_next = (freeAt + 1) % 256;
  }
  g_featsByPawn[freeAt] = {pawn, comp, -1, {-1, -1}, 0};
}
static void *FeatsCompOf(void *pawn) {
  for (FeatsByPawn &e : g_featsByPawn)
    if (e.pawn == pawn && IsReadable(e.comp, OFF_COMPONENT_OWNER + 8) &&
        *(void **)((uint8_t *)e.comp + OFF_COMPONENT_OWNER) == pawn)
      return e.comp;
  return nullptr;
}

static bool HavocLiveShip(const FeatsByPawn &e);
// Turbo TDM, once a second. Two officer abilities (Clear Feats, Desperate
// Measures) clear a ship's feats except a list, DFSB(...&ModifierTurbo): it
// names ModifierTurbo but not ModifierFireRate, so that one would stay off until
// the next ship. Put back, whether it was removed or only switched off.
#define RVA_FEATS_FIND 0x345FF0 // (comp, FName) -> UYFeat* or null
#define RVA_FEAT_ENABLE 0x33F060 // UYFeat::Enable(feat, bool)
#define OFF_FEAT_ENABLED 0x24
#define OFF_FEATS_ENTERED_MATCH 0x1A9 // see HavocForEachFeat
static void TurboFeatsTick() {
  FNameMin name{};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&name, TURBO_FIRE_RATE_FEAT, 1);
  static int s_smoke = -1, s_tick = 0;
  if (s_smoke < 0)
    s_smoke = SwitchOn("DN_HOST_TURBO_SMOKE", "dn_host_turbo_smoke.txt") ? 1 : 0;
  ++s_tick;
  for (FeatsByPawn &e : g_featsByPawn) {
    if (!HavocLiveShip(e))
      continue;
    if (s_smoke) // a test host has no players: AI ships stand in
      ((uint8_t *)e.comp)[OFF_FEATS_ENTERED_MATCH] = 1;
    if (!((uint8_t *)e.comp)[OFF_FEATS_ENTERED_MATCH])
      continue;
    __try {
      if (s_smoke && s_tick % 5 == 0) { // what the two abilities do, both ways
        uint8_t *f = ((uint8_t *(__fastcall *)(void *, uint64_t))(g_base + RVA_FEATS_FIND))(e.comp, *(uint64_t *)&name);
        if (f && s_tick % 10 == 0)
          ((void(__fastcall *)(void *, uint8_t))(g_base + RVA_FEAT_ENABLE))(f, 0);
        else if (f)
          ((void(__fastcall *)(void *, uint64_t))(g_base + 0x359770))(e.comp, *(uint64_t *)&name); // RemoveFeat
      }
      uint8_t *feat = ((uint8_t *(__fastcall *)(void *, uint64_t))(g_base + RVA_FEATS_FIND))(e.comp, *(uint64_t *)&name);
      if (feat && feat[OFF_FEAT_ENABLED])
        continue;
      bool ok = true;
      if (feat)
        ((void(__fastcall *)(void *, uint8_t))(g_base + RVA_FEAT_ENABLE))(feat, 1);
      else
        ok = ((tAddFeat)(g_base + RVA_FEATS_ADD_FEAT))(e.comp, *(uint64_t *)&name);
      static int s_logged = 0;
      if (s_logged++ < 20 || !ok)
        Logf("turbo modifiers: fire rate %s on %s %p -> %s", feat ? "was off, switched on" : "was removed, added again",
             ClassNameOf(e.pawn), e.pawn, ok ? "ok" : "FAILED");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      Logf("turbo modifiers: EXCEPTION restoring the fire rate on %p", e.pawn);
      e.pawn = nullptr;
    }
  }
}

// Every director tick: put each player's bought boosts on their current ship.
// A second copy of a feat (2026-12-22). AddFeat 0x337850 adds a stack to a feat
// the ship already has only when the feat's +0x51 is set, which is its row's
// m_stackOnAdding (0x343B40 copies row +0x38). Every HVC_Boost_* and HVC_PEM_*
// row has it true in the data table, but the row the host gets comes from the
// tune data (0x3C9A40 / 0x3C9FF0), and those two read only m_enabling,
// m_triggers and m_effects: the flag stays 0 and the second copy is refused --
// five +5% enemy boosts counted as one, and a player's second purchase of a
// boost did nothing. So the flag is put back on the ship's own copy first.
// Wave modifiers (m_stackOnAdding false in the table) are not touched.
#define OFF_FEAT_STACK_ON_ADDING 0x51
#define RVA_PAWN_GET_MAX_HEALTH 0x57AE40
typedef uint8_t *(__fastcall *tFindFeat)(void *comp, uint64_t name);
static bool HavocAddStackingFeat(void *comp, uint64_t name, bool *second) {
  uint8_t *have = ((tFindFeat)(g_base + RVA_FEATS_FIND))(comp, name);
  *second = have != nullptr;
  if (have)
    have[OFF_FEAT_STACK_ON_ADDING] = 1;
  return ((tAddFeat)(g_base + RVA_FEATS_ADD_FEAT))(comp, name);
}
static float PawnHealthNow(void *pawn) {
  __try {
    return ((tPawnGetHealth)(g_base + RVA_PAWN_GET_HEALTH))(pawn);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}
static bool HavocPawnIsPlayer(void *pawn);
static float HavocMaxHealth(void *pawn) {
  __try {
    return ((tPawnGetHealth)(g_base + RVA_PAWN_GET_MAX_HEALTH))(pawn);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -1.0f;
  }
}

static void HavocApplyBoosts() {
  for (HavocPlayer &p : g_hvcPlayers) {
    if (!p.pc || !p.nOwned || !IsReadable((uint8_t *)p.pc + OFF_CONTROLLER_PAWN, 8))
      continue;
    void *pawn = *(void **)((uint8_t *)p.pc + OFF_CONTROLLER_PAWN);
    if (!pawn)
      continue;
    if (pawn != p.appliedPawn)
      p.appliedPawn = pawn, p.nApplied = 0;
    if (p.nApplied >= p.nOwned)
      continue;
    void *comp = FeatsCompOf(pawn);
    if (!comp)
      continue;
    for (; p.nApplied < p.nOwned; ++p.nApplied) {
      const HavocBoost &b = kHavocBoosts[p.owned[p.nApplied]];
      FNameMin name{};
      ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&name, b.feat, 1);
      bool ok = false, second = false;
      __try {
        ok = HavocAddStackingFeat(comp, *(uint64_t *)&name, &second);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("havoc: AddFeat(%ls) faulted on %p", b.feat, comp);
      }
      Logf("havoc: boost feat %ls on %s for %p -> %s%s (max health %.0f)", b.feat, ClassNameOf(pawn), p.pc,
           ok ? "added" : "FAILED", second ? ", stacked" : "", HavocMaxHealth(pawn));
    }
  }
}

static void HavocScorePickup(uint8_t *gm, int xp); // with the Havoc scoring events
static void __fastcall HookIntParmExecThunk(void *ctx, uint8_t *stack, void *result) {
  const char *n = CalledNativeName(stack);
  int32_t v = 0;
  if (*(void **)(stack + 0x20))
    ((void(__fastcall *)(void *, void *, void *))(g_base + RVA_FFRAME_STEP))(stack, *(void **)(stack + 0x18), &v);
  else {
    uint8_t *prop = *(uint8_t **)(stack + 0x80);
    *(void **)(stack + 0x80) = *(void **)(prop + 0x28);
    ((void(__fastcall *)(void *, void *, void *))(g_base + RVA_FFRAME_STEP_EXPLICIT_PROPERTY))(stack, &v, prop);
  }
  if (*(uint8_t **)(stack + 0x20))
    ++*(uint8_t **)(stack + 0x20);
  if (!n)
    return;
  if (!strcmp(n, "AddNPCToEnemyList")) {
    LONG i = InterlockedIncrement(&g_hvcEnemyCount) - 1;
    if (i < 256)
      g_hvcEnemyIds[i] = v;
    else
      InterlockedDecrement(&g_hvcEnemyCount);
    Logf("havoc: AddNPCToEnemyList(%d) on %s (list %ld)", v, ClassNameOf(ctx), g_hvcEnemyCount);
    return;
  }
  if (!strcmp(n, "AddXPForGroup")) {
    HavocAddXP((uint8_t *)ctx, v, "AddXPForGroup");
    HavocScorePickup((uint8_t *)ctx, v);
    return;
  }
  static char s_seen[16][48];
  static int s_nseen = 0;
  for (int i = 0; i < s_nseen; ++i)
    if (!strcmp(s_seen[i], n))
      return;
  if (s_nseen < 16)
    snprintf(s_seen[s_nseen++], sizeof s_seen[0], "%s", n);
  Logf("havoc: BP called compiled-out native %s(%d) on %s (first call)", n, v, ClassNameOf(ctx));
}

// ---------------------------------------------------------------------------
// Havoc, stage 2 (2026-10-19): the rules the PR's director guessed or left
// out, from GameState_Havoc_BP / PVE_HordeManager_BP bytecode (tools/bpdump),
// the client's own code and the Havoc data tables.
//
// Wave over. GameState_Havoc_BP CheckWaveOver: when GetNumberOfRemainingWave
// Enemies <= 0 AND m_numEnemiesKilledThisWave >= m_maxWaveEnemies + the
// bridgehead spawns, it sets god mode and -- once every XP drop is picked up
// or gone (AllXPDropsPickedUp, set by the pickups' CompleteBuffPodObjective
// IfAllRetrieved) and 2 s later -- calls SetSpecialWaveConditionsFulfilled
// (true). That native is compiled out (bool exec thunk 0x777000 -> the bare
// `ret` 0x1AA9450, same shape as the int thunk 0x742E90), so the hook below
// records it and the director ends the wave on it.
#define RVA_BOOL_PARM_EXEC_THUNK 0x777000
static tExecThunk g_origBoolParmExecThunk = nullptr;
static volatile LONG g_hvcWaveConditions = 0;
static const char *CalledNativeName(uint8_t *stack);
static void StepParm(uint8_t *stack, void *out);

static void __fastcall HookBoolParmExecThunk(void *ctx, uint8_t *stack, void *result) {
  const char *n = CalledNativeName(stack);
  int32_t v = 0;
  StepParm(stack, &v);
  if (*(uint8_t **)(stack + 0x20))
    ++*(uint8_t **)(stack + 0x20);
  if (!n)
    return;
  if (!strcmp(n, "SetSpecialWaveConditionsFulfilled")) {
    LONG before = InterlockedExchange(&g_hvcWaveConditions, v ? 1 : 0);
    if (before != (v ? 1 : 0))
      Logf("havoc: BP SetSpecialWaveConditionsFulfilled(%d) on %s", v ? 1 : 0, ClassNameOf(ctx));
    return;
  }
  static char s_seen[16][48];
  static int s_nseen = 0;
  for (int i = 0; i < s_nseen; ++i)
    if (!strcmp(s_seen[i], n))
      return;
  if (s_nseen < 16)
    snprintf(s_seen[s_nseen++], sizeof s_seen[0], "%s", n);
  Logf("havoc: BP called compiled-out native %s(%d) on %s (first call)", n, v, ClassNameOf(ctx));
}

// Kill XP. GameMode_Havoc_BP m_monsterKillXP = 25 (DefaultHavoc.ini says 10;
// the BP default wins), and the scoring table's HavocXPKill row scores the
// same 25. The native that paid it is compiled out with the rest of the
// server's death path. GUESS: every listed wave enemy's death pays it to the
// group (AddXPForGroup's rule); the killer is not known here.
static int HavocMonsterKillXP(uint8_t *gm) {
  static void *s_for = nullptr;
  static int s_xp = 0;
  if (s_for != gm) {
    s_for = gm;
    int off = PropOffset((UObjectMin *)gm, "m_monsterKillXP");
    s_xp = off > 0 && IsReadable(gm + off, 4) ? *(int32_t *)(gm + off) : 0;
    if (s_xp < 0 || s_xp > 10000)
      s_xp = 0;
    Logf("havoc: kill XP %d per enemy (m_monsterKillXP)", s_xp);
  }
  return s_xp;
}
static void HavocAddXP(uint8_t *gm, int xp, const char *why, void *contributor);
// Havoc's three scoring events (2026-12-22). The scoring table has HavocXPKill
// (68, score 25), HavocXPPickup (69, 275) and HavocXPBossPickup (70, 750), and
// the host loads them into the mode's table ("HVC"), but nothing in the exe
// fires them: no popups, no score, no kills. Their scores are exactly the XP
// the game grants for the same things: m_monsterKillXP 25 and the
// AddXPForGroup(275) / (750) of the pickups (host logs). They are fired the way
// the game's own scoring handlers do: the row from the manager's data manager
// (0x41E540(mgr +0x5E8, id, out)), then 0x41CF90(mgr, player state, row, 0).
// The row buffer is set up as 0x415AF0 does (id 'K' = none, FTexts at +0x18,
// +0x60, +0x78) and freed with 0x3E8420.
// GUESS: a kill scores for the player who made it, a pickup for every player
// (its XP is the group's too).
#define SCORING_EVENT_HAVOC_KILL 68
#define SCORING_EVENT_HAVOC_PICKUP 69
#define SCORING_EVENT_HAVOC_BOSS_PICKUP 70
#define RVA_SCORING_GET_EVENT_INFO 0x41E540
#define RVA_SCORING_GIVE_EVENT 0x41CF90
#define RVA_SCORING_EVENT_FREE 0x3E8420
#define RVA_FTEXT_CTOR 0xC1C180
#define OFF_SCORING_MGR_DATA 0x5E8
#define OFF_SCORING_ROW_SCORE 0x94
static bool HavocScoreEvent(uint8_t *gm, void *pri, uint8_t event, int32_t *rowScore = nullptr) {
  bool ok = false;
  __try {
    uint8_t *mgr = IsReadable(gm + OFF_GM_SCORING_MGR, 8) ? *(uint8_t **)(gm + OFF_GM_SCORING_MGR) : nullptr;
    void *data = mgr && IsReadable(mgr + OFF_SCORING_MGR_DATA, 8) ? *(void **)(mgr + OFF_SCORING_MGR_DATA) : nullptr;
    if (!data)
      return false;
    alignas(16) uint8_t row[0x100] = {};
    row[0] = 'K';
    static const int kTexts[3] = {0x18, 0x60, 0x78};
    for (int o : kTexts)
      ((void(__fastcall *)(void *))(g_base + RVA_FTEXT_CTOR))(row + o);
    ((void(__fastcall *)(void *, uint8_t, void *))(g_base + RVA_SCORING_GET_EVENT_INFO))(data, event, row);
    ok = row[0] == event;
    if (rowScore)
      *rowScore = *(int32_t *)(row + OFF_SCORING_ROW_SCORE);
    if (ok && pri)
      ((void(__fastcall *)(void *, void *, void *, void *))(g_base + RVA_SCORING_GIVE_EVENT))(mgr, pri, row, nullptr);
    ((void(__fastcall *)(void *))(g_base + RVA_SCORING_EVENT_FREE))(row);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("havoc: EXCEPTION 0x%08X firing scoring event %d", GetExceptionCode(), event);
    return false;
  }
  return ok;
}
static void HavocScorePickup(uint8_t *gm, int xp) {
  uint8_t event = xp == 750 ? SCORING_EVENT_HAVOC_BOSS_PICKUP : xp == 275 ? SCORING_EVENT_HAVOC_PICKUP : 0;
  if (!event || !IsReadable(gm + OFF_GM_GAMESTATE, 8) || !ClassChainContains((UObjectMin *)gm, "YGameMode_Havoc"))
    return;
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(*(uint8_t **)(gm + OFF_GM_GAMESTATE), pcs, 16), scored = 0;
  for (int i = 0; i < npc; ++i)
    scored += HavocScoreEvent(gm, *(uint8_t **)(pcs[i] + OFF_PC_PLAYER_STATE), event);
  Logf("havoc: pickup of %d XP -> scoring event %d for %d of %d player(s)", xp, event, scored, npc);
}
// AYGameMode_Multiplayer::Killed 0x375850, hooked once for every host. The
// PvE modes (PVE / Escort / Destroy, vtable 0x2E99D88; Horde, 0x2E9B108) hold
// it too and are left as they were: only the capture-points family records.
//   - Conquest: YGameMode_Territory's vtable (0x2EA06D8, written by its ctor
//     0x3627F0; the capture-points parent's 0x2E96BD0 too) holds 0x375850
//     itself at Killed's slot +0x860, so HookTdmKilled never ran and no
//     Conquest kill ever counted for a contract (0 of 86 host logs). Recorded
//     here, by the same rules; nothing else about the kill is touched.
//   - TDM family: 0x375F30 calls it (at 0x375FA4) and records itself
//     (g_inTdmKilled).
//   - Havoc: its slot is a jump here. Scored below; its kills are PvE and
//     still do not count for contracts.
#define RVA_MULTIPLAYER_KILLED 0x375850
static tTdmKilled g_origMultiplayerKilled = nullptr;
static bool HostIsHavoc();
static void HavocScoreKill(void *gm, void *killer, void *victimCtrl, void *victimPawn) {
  __try {
    if (killer && killer != victimCtrl && victimPawn && IsReadable(killer, OFF_PC_PLAYER_STATE + 8) &&
        ClassChainContains((UObjectMin *)killer, "PlayerController") &&
        !(victimCtrl && IsReadable(victimCtrl, sizeof(UObjectMin)) &&
          ClassChainContains((UObjectMin *)victimCtrl, "PlayerController"))) {
      bool ok = HavocScoreEvent((uint8_t *)gm, *(void **)((uint8_t *)killer + OFF_PC_PLAYER_STATE), SCORING_EVENT_HAVOC_KILL);
      static int s_logged = 0;
      if (s_logged++ < 20 || !ok)
        Logf("havoc: %s destroyed by player %p -> HAVOC KILL %s", ClassNameOf(victimPawn), killer, ok ? "scored" : "NOT scored");
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("havoc: EXCEPTION scoring a kill");
  }
}
static void __fastcall HookMultiplayerKilled(void *gm, void *killer, void *victimCtrl, void *victimPawn,
                                             void *damageType) {
  bool havoc = HostIsHavoc();
  if (havoc)
    HavocScoreKill(gm, killer, victimCtrl, victimPawn);
  bool record = false;
  __try {
    record = !havoc && !g_inTdmKilled && ClassChainContains((UObjectMin *)gm, "YGameMode_CapturePoints");
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  if (!record) {
    g_origMultiplayerKilled(gm, killer, victimCtrl, victimPawn, damageType);
    return;
  }
  int victimClass = -1;
  __try {
    victimClass = KilledShipClass(killer, victimCtrl, victimPawn);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  g_killedShipClass = victimClass; // for OnCaptainKill: the scorer runs inside
  g_killRecorded = 0;
  g_origMultiplayerKilled(gm, killer, victimCtrl, victimPawn, damageType);
  g_killedShipClass = -1;
  if (victimClass < 0)
    return;
  __try {
    RecordFinalBlow(killer, victimClass);
    static int s_logged = 0;
    if (s_logged++ < 40)
      Logf("kills: class %d ship destroyed (Multiplayer Killed) -- final blow %p, %d CaptainKill credit(s)", victimClass,
           killer, g_killRecorded);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("kills: EXCEPTION recording a kill");
  }
}
static void HavocTellHordeManager(uint8_t *gs, void *pawn, int npcId); // after CallNamed
static void HavocOnEnemyKilled(uint8_t *gm) {
  int xp = HavocMonsterKillXP(gm);
  if (xp > 0)
    HavocAddXP(gm, xp, "enemy kill (m_monsterKillXP)", nullptr);
}

// Enemies on the list still alive: entry not yet spawned (the scene tick will
// spawn it), or its pawn live and not in state 2/3 (OFF_PAWN_STATE, the AI's
// own dead/dying filter 0x57BD10). Dead ids drop off the list.
static int HavocCountAliveEnemies(uint8_t *gm, uint8_t *gs) {
  uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  if (!scene || !IsReadable(scene + OFF_SCENE_NPCS, 16))
    return -1;
  uint8_t *arr = *(uint8_t **)(scene + OFF_SCENE_NPCS);
  int cnt = *(int32_t *)(scene + OFF_SCENE_NPCS_COUNT);
  int n = (int)g_hvcEnemyCount, alive = 0, keep = 0;
  for (int i = 0; i < n && i < 256; ++i) {
    int id = (int)g_hvcEnemyIds[i];
    bool live = false;
    if (arr && id >= 0 && id < cnt && IsReadable(arr + (size_t)id * NPC_SPAWN_SIZE, NPC_SPAWN_SIZE)) {
      uint8_t *e = arr + (size_t)id * NPC_SPAWN_SIZE;
      if (!e[OFF_NPCSPAWN_INSTANCED])
        live = true;
      else {
        uint8_t *pawn = (uint8_t *)((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(e + OFF_NPCSPAWN_PAWN);
        live = pawn && IsReadable(pawn + OFF_PAWN_STATE, 1) && pawn[OFF_PAWN_STATE] != 2 && pawn[OFF_PAWN_STATE] != 3;
        if (!live) {
          // A listed id leaves the list exactly once, so this counts each kill
          // once. A pawn already destroyed (weak ptr null) is counted but not
          // broadcast: the BP spawns the pickup at KilledYPawn's transform and
          // a null pawn would drop it at the origin.
          *(int32_t *)(gs + OFF_HVC_GS_KILLED) += 1;
          HavocOnEnemyKilled(gm);
          if (pawn) {
            struct { void *pawn; int32_t npcId; int32_t pad; } parms = {pawn, id, 0};
            // GUESS: KilledNPCID is the combat-scene spawn index (the id the
            // enemy-list hook records); the BP only forwards it, the XP pickup
            // path does not read it.
            ((void (*)(void *, void *))(g_base + RVA_MULTICAST_BROADCAST_NOPARMS))(gm + OFF_HVC_GM_ON_ANY_NPC_KILLED,
                                                                                  &parms);
          }
          Logf("havoc: enemy %d died (pawn %p) -> killed %d%s", id, pawn, *(int32_t *)(gs + OFF_HVC_GS_KILLED),
               pawn ? ", OnAnyNPCKilled broadcast" : ", pawn gone: no XP drop");
          HavocTellHordeManager(gs, pawn, id);
        }
      }
    }
    if (live) {
      g_hvcEnemyIds[keep++] = id;
      ++alive;
    }
  }
  // ids appended by the hook while we pruned stay at the tail
  LONG now = g_hvcEnemyCount;
  for (LONG i = n; i < now && i < 256; ++i)
    g_hvcEnemyIds[keep++] = g_hvcEnemyIds[i];
  InterlockedExchange(&g_hvcEnemyCount, keep);
  return alive;
}

static bool HostIsHavoc() {
  const wchar_t *cmd = GetCommandLineW();
  return cmd && wcsstr(cmd, L"-GameMode=Havoc ") != nullptr;
}

// ---------------------------------------------------------------------------
// Havoc wave modifiers (stage 2). The wave modifier component's server half is
// compiled out; the client half is intact: AYGameState_Havoc::
// ClientUpdateActiveWaveModifier(activeModifierNames, activePermanentEnemy
// ModifierNames) (thunk 0x7479B0, two TArray<FName>; parameter names from the
// UFunction construction 0x8D5071) fills the HUD's modifier list.
// Rules from the data: YHavocWaveModifierComponent m_desiredModifierSlotsNum
// = 2 (DefaultHavoc.ini), "NoModifier" fills an empty slot, "BossWave" marks
// a boss wave (DN_HavocBossWaves_DT 7/12/17/22). A row is eligible when
// m_minWave <= wave <= m_maxWave (-1 = open; 999 = never), weight > 0, and no
// chosen row lists it in m_excludes (or it a chosen row). Its m_feats go on
// the ships of m_affectedTeam for the wave and come off at its end.
// Permanent enemy modifiers (DN_HavocPermanentEnemyModifiers_DT): every row
// with m_wave <= the wave applies to every enemy ship; AddFeat (0x337850)
// stacks a feat the ship already has when the feat allows it (existing +0x51,
// 0x14033F060), which is how the repeated HVC_PEM_EnemyDamageBoost5 rows add up.
// GUESS: the selection is weighted random without repeats; boss waves get only
// "BossWave". The original's selection code is not in this exe.
struct HavocModifier {
  const wchar_t *id, *feats, *excludes;
  int minWave, maxWave, weight;
  char team; // 'A' all, 'P' players, 'E' enemies, 'N' none
};
struct HavocEnemyBoost {
  const wchar_t *id, *feat;
  int wave;
};
// DN_HavocModifiers_DT, verbatim (generated 2026-10-19): row, m_feats, m_excludes,
// m_minWave, m_maxWave, m_weight, m_affectedTeam (A all / P players / E enemies /
// N none). Feats and excludes are ";"-separated, as in the table.
static const HavocModifier kHavocModifiers[] = {
    {L"NoModifier", L"", L"", 0, 0, 1, 'N'},
    {L"BossWave", L"", L"", 999, 1, 0, 'A'},
    {L"HVC_enemies_damageresistanceFrontFull_damageresistanceBackNegative", L"HVC_damageresistanceFrontFull_damageresistanceBackNegative_1;HVC_damageresistanceFrontFull_damageresistanceBackNegative_2", L"", 1, -1, 1, 'A'},
    {L"HVC_global_abilitiesDamageHigh_abilitiesCooldownHigh", L"HVC_abilitiesDamageHigh_abilitiesCooldownHigh", L"HVC_global_abilitiesDamageLow_abilitiesCooldownLow", 1, -1, 1, 'A'},
    {L"HVC_global_abilitiesDamageLow_abilitiesCooldownLow", L"HVC_abilitiesDamageLow_abilitiesCooldownLow", L"HVC_global_abilitiesDamageHigh_abilitiesCooldownHigh", 1, -1, 1, 'A'},
    {L"HVC_global_damageresistanceBackNegative", L"HVC_damageresistanceBackNegative", L"", 1, -1, 1, 'A'},
    {L"HVC_global_energyNone", L"HVC_energyNone", L"HVC_global_energyRegenFast_energyCooldownLow_energyMaxLow;HVC_global_energyRegenHit_abilitiesCooldownHit;HVC_global_energyRegenNone_energyMaxHigh;HVC_players_energyFullKill_energyRegenNone;HVC_players_movementNone_movementFast;", 1, -1, 1, 'A'},
    {L"HVC_global_energyRegenFast_energyCooldownLow_energyMaxLow", L"HVC_energyRegenFast_energyCooldownLow_energyMaxLow", L"HVC_global_energyNone;HVC_players_energyFullKill_energyRegenNone;HVC_global_energyRegenNone_energyMaxHigh;", 1, -1, 1, 'A'},
    {L"HVC_global_energyRegenHit_abilitiesCooldownHit", L"HVC_energyRegenHit_abilitiesCooldownHit", L"HVC_global_energyNone", 1, -1, 1, 'A'},
    {L"HVC_global_energyRegenNone_energyMaxHigh", L"HVC_energyRegenNone_energyMaxHigh", L"HVC_global_energyNone;HVC_global_energyRegenFast_energyCooldownLow_energyMaxLow;HVC_players_energyFullKill_energyRegenNone;", 1, -1, 1, 'A'},
    {L"HVC_global_energyUnlimted_healthDecreaseHit", L"HVC_energyUnlimted_healthDecreaseHit_1;HVC_energyUnlimted_healthDecreaseHit_2;", L"", 999, -1, 1, 'A'},
    {L"HVC_global_healthRegenFast_healthCooldownHigh", L"HVC_healthRegenFast_healthCooldownHigh", L"HVC_global_healthRegenHit_healthRegenSlow;HVC_global_healthRegenNone_healthMaxHigh;HVC_players_healthFullKill_healthRegenNone;", 1, -1, 1, 'A'},
    {L"HVC_global_healthRegenHit_healthRegenSlow", L"HVC_healthRegenHit_healthRegenSlow_1;HVC_healthRegenHit_healthRegenSlow_2", L"HVC_global_healthRegenFast_healthCooldownHigh;HVC_players_healthFullKill_healthRegenNone", 1, -1, 1, 'A'},
    {L"HVC_global_healthRegenNone_healthMaxHigh", L"HVC_healthRegenNone_healthMaxHigh", L"HVC_global_healthRegenFast_healthCooldownHigh;HVC_players_healthFullKill_healthRegenNone", 1, -1, 1, 'A'},
    {L"HVC_global_weaponFirerateLow_weaponDamageHigh", L"HVC_weaponFirerateLow_weaponDamageHigh", L"", 1, -1, 1, 'A'},
    {L"HVC_players_abilitiesCooldownResetKill", L"HVC_abilitiesCooldownResetKill", L"", 1, -1, 1, 'A'},
    {L"HVC_players_aimLowWhileMoving_movementForwardFast", L"HVC_aimLowWhileMoving_movementForwardFast", L"", 1, -1, 1, 'A'},
    {L"HVC_players_movementNone_movementFast", L"HVC_movementNone_movementFast_1;HVC_movementNone_movementFast_2;", L"HVC_global_energyNone", 1, -1, 1, 'P'},
    {L"HVC_players_energyFullKill_energyRegenNone", L"HVC_energyFullKill_energyRegenNone_1;HVC_energyFullKill_energyRegenNone_2;", L"HVC_global_energyRegenNone_energyMaxHigh;HVC_global_energyRegenFast_energyCooldownLow_energyMaxLow;HVC_global_energyNone;", 1, -1, 1, 'A'},
    {L"HVC_players_energyMaxDecreaseKill", L"HVC_energyMaxDecreaseKill", L"", 999, -1, 1, 'A'},
    {L"HVC_players_energyUnlimted_wheelRestrictions_healthRegenNone", L"HVC_energyUnlimted_wheelRestrictions", L"", 999, -1, 1, 'A'},
    {L"HVC_players_healingNone_healingDamageresistanceFull", L"HVC_healingNone_healingDamageresistanceFull_1;HVC_healingNone_healingDamageresistanceFull_2;HVC_healingNone_healingDamageresistanceFull_3;", L"", 1, -1, 1, 'P'},
    {L"HVC_players_healthFullKill_healthRegenNone", L"HVC_healthFullKill_healthRegenNone_1;HVC_healthFullKill_healthRegenNone_2;", L"HVC_global_healthRegenNone_healthMaxHigh;HVC_global_healthRegenHit_healthRegenSlow;HVC_global_healthRegenFast_healthCooldownHigh;", 1, -1, 1, 'A'},
    {L"HVC_players_healthMaxDecreaseKill", L"HVC_healthMaxDecreaseKill", L"", 999, -1, 1, 'A'},
    {L"HVC_players_healthMaxIncreaseHeal", L"HVC_healthMaxIncreaseHeal", L"", 999, -1, 1, 'A'},
    {L"HVC_players_movementVerticalNone", L"HVC_movementVerticalNone", L"", 999, -1, 1, 'A'},
};
// DN_HavocPermanentEnemyModifiers_DT, verbatim: row, m_feats, m_wave.
static const HavocEnemyBoost kHavocEnemyBoosts[] = {
    {L"EnemyBoost_01_Damage", L"HVC_PEM_EnemyDamageBoost5", 3},
    {L"EnemyBoost_01_Health", L"HVC_PEM_EnemyHealthBoost5", 3},
    {L"EnemyBoost_02_Damage", L"HVC_PEM_EnemyDamageBoost5", 4},
    {L"EnemyBoost_02_Health", L"HVC_PEM_EnemyHealthBoost5", 4},
    {L"EnemyBoost_03_Damage", L"HVC_PEM_EnemyDamageBoost5", 5},
    {L"EnemyBoost_03_Health", L"HVC_PEM_EnemyHealthBoost5", 5},
    {L"EnemyBoost_04_Damage", L"HVC_PEM_EnemyDamageBoost5", 6},
    {L"EnemyBoost_04_Health", L"HVC_PEM_EnemyHealthBoost5", 6},
    {L"EnemyBoost_05_Damage", L"HVC_PEM_EnemyDamageBoost5", 8},
    {L"EnemyBoost_05_Health", L"HVC_PEM_EnemyHealthBoost5", 8},
    {L"EnemyBoost_06_Damage", L"HVC_PEM_EnemyDamageBoost5", 9},
    {L"EnemyBoost_06_Health", L"HVC_PEM_EnemyHealthBoost5", 9},
    {L"EnemyBoost_07_Damage", L"HVC_PEM_EnemyDamageBoost10", 10},
    {L"EnemyBoost_07_Health", L"HVC_PEM_EnemyHealthBoost10", 10},
    {L"EnemyBoost_08_Damage", L"HVC_PEM_EnemyDamageBoost10", 11},
    {L"EnemyBoost_08_Health", L"HVC_PEM_EnemyHealthBoost10", 11},
    {L"EnemyBoost_09_Damage", L"HVC_PEM_EnemyDamageBoost10", 13},
    {L"EnemyBoost_09_Health", L"HVC_PEM_EnemyHealthBoost10", 13},
    {L"EnemyBoost_10_Damage", L"HVC_PEM_EnemyDamageBoost10", 14},
    {L"EnemyBoost_10_Health", L"HVC_PEM_EnemyHealthBoost10", 14},
    {L"EnemyBoost_11_Damage", L"HVC_PEM_EnemyDamageBoost10", 15},
    {L"EnemyBoost_11_Health", L"HVC_PEM_EnemyHealthBoost10", 15},
    {L"EnemyBoost_12_Damage", L"HVC_PEM_EnemyDamageBoost10", 16},
    {L"EnemyBoost_12_Health", L"HVC_PEM_EnemyHealthBoost10", 16},
    {L"EnemyBoost_13_Damage", L"HVC_PEM_EnemyDamageBoost15", 18},
    {L"EnemyBoost_13_Health", L"HVC_PEM_EnemyHealthBoost15", 18},
    {L"EnemyBoost_14_Damage", L"HVC_PEM_EnemyDamageBoost15", 19},
    {L"EnemyBoost_14_Health", L"HVC_PEM_EnemyHealthBoost15", 19},
    {L"EnemyBoost_15_Damage", L"HVC_PEM_EnemyDamageBoost15", 20},
    {L"EnemyBoost_15_Health", L"HVC_PEM_EnemyHealthBoost15", 20},
    {L"EnemyBoost_16_Damage", L"HVC_PEM_EnemyDamageBoost15", 21},
    {L"EnemyBoost_16_Health", L"HVC_PEM_EnemyHealthBoost15", 21},
    {L"EnemyBoost_17_Damage", L"HVC_PEM_EnemyDamageBoost15", 23},
    {L"EnemyBoost_17_Health", L"HVC_PEM_EnemyHealthBoost15", 23},
};
// DN_HavocBossWaves_DT m_waveNumber.
static const int kHavocBossWaves[] = {7, 12, 17, 22};
static const int kHavocModifierCount = (int)(sizeof kHavocModifiers / sizeof kHavocModifiers[0]);
static const int kHavocEnemyBoostCount = (int)(sizeof kHavocEnemyBoosts / sizeof kHavocEnemyBoosts[0]);
#define RVA_FEATS_REMOVE_FEAT 0x359770 // (featsComp, FName): RemoveFeat thunk 0x76ECE0's body
typedef void(__fastcall *tRemoveFeat)(void *featsComp, uint64_t featName);

static int g_hvcActiveMods[2] = {-1, -1}; // kHavocModifiers index
static volatile LONG g_hvcModGen = 0;      // bumped per wave: pawns re-check their feats
static int g_hvcModWave = 0;               // the wave the active modifiers are for

static int HavocModifierIndex(const wchar_t *id) {
  for (int i = 0; i < kHavocModifierCount; ++i)
    if (!wcscmp(kHavocModifiers[i].id, id))
      return i;
  return -1;
}
static bool HavocListHas(const wchar_t *list, const wchar_t *id) {
  size_t n = wcslen(id);
  for (const wchar_t *p = list; p && *p;) {
    const wchar_t *e = wcschr(p, L';');
    size_t len = e ? (size_t)(e - p) : wcslen(p);
    if (len == n && !wcsncmp(p, id, n))
      return true;
    p = e ? e + 1 : nullptr;
  }
  return false;
}
static bool HavocIsBossWave(int wave) {
  for (int w : kHavocBossWaves)
    if (w == wave)
      return true;
  return false;
}
static uint32_t HavocRand() {
  static uint32_t s = 0;
  if (!s)
    s = GetTickCount() | 1;
  s ^= s << 13, s ^= s >> 17, s ^= s << 5;
  return s;
}

// Calls a UFunction, filling each parameter by its NAME (and class).
typedef void (*tNamedFill)(uint8_t *parms, const char *propClass, const char *propName, uint32_t off, void *ctx);
static bool CallNamed(void *obj, const wchar_t *name, tNamedFill fill, void *ctx) {
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return false;
  FNameMin n = {};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, name, 1 /* FNAME_Add */);
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(obj, *(uint64_t *)&n);
  if (!fn || !IsReadable((uint8_t *)fn + 0x40, 8))
    return false;
  alignas(16) uint8_t parms[256] = {};
  UObjectMin *pp = *(UObjectMin **)((uint8_t *)fn + 0x38);
  for (int j = 0; pp && j < 8 && IsReadable(pp, 0x58); ++j) {
    uint32_t off = *(uint32_t *)((uint8_t *)pp + 0x50);
    const char *pn = NameText(pp->Name);
    if (fill && off < sizeof parms - 16)
      fill(parms, ClassNameOf(pp), pn ? pn : "", off, ctx);
    pp = *(UObjectMin **)((uint8_t *)pp + 0x28);
  }
  void **vt = *(void ***)obj;
  __try {
    ((tProcessEventVirt)vt[VT_PROCESS_EVENT / 8])(obj, fn, parms);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("havoc: EXCEPTION in %ls on %s", name, ClassNameOf(obj));
    return false;
  }
  return true;
}

// PVE_HordeManager_BP counts a wave's kills itself (ShipsKilledThisWave, back
// to 0 with the wave) and spawns each entry of the wave's Reinforcements when
// the count EQUALS its KillCount -- all in its OnEnemyNPCKilled(killedYPawn,
// killedNPCID), so every kill has to be told once. Nothing in the exe sends
// that event (its FName global 0x3E105A8 has no reader), so no reinforcement
// ever came: wave 4 reached 5 of 7 ships, wave 6 4 of 12, and those waves ended
// on the 60 s fallback (2026-12-22). New ships reach the enemy list through the
// Blueprint's own AddNPCToEnemyList.
struct HavocKilledArgs { void *pawn; int32_t id; };
static void FillKilledArgs(uint8_t *parms, const char *, const char *pn, uint32_t off, void *ctx) {
  HavocKilledArgs *a = (HavocKilledArgs *)ctx;
  if (!strcmp(pn, "killedYPawn"))
    *(void **)(parms + off) = a->pawn;
  else if (!strcmp(pn, "killedNPCID"))
    *(int32_t *)(parms + off) = a->id;
}
static void HavocTellHordeManager(uint8_t *gs, void *pawn, int npcId) {
  UObjectMin *hm = *(UObjectMin **)(gs + OFF_HVC_GS_HORDE_MANAGER);
  if (!hm || !IsReadable(hm, sizeof(UObjectMin)) || !ClassChainContains(hm, "YPVEEventManager"))
    return;
  HavocKilledArgs a = {pawn, npcId};
  LONG before = g_hvcEnemyCount;
  bool ok = CallNamed(hm, L"OnEnemyNPCKilled", FillKilledArgs, &a);
  if (!ok || g_hvcEnemyCount != before)
    Logf("havoc: OnEnemyNPCKilled(%d) -> %s", npcId, ok ? "REINFORCEMENTS" : "NOT FOUND on the horde manager");
}

struct HavocNameArrays {
  FNameMin active[4];
  int nActive;
  FNameMin permanent[64];
  int nPermanent;
};
static void FillModifierArrays(uint8_t *parms, const char *pc, const char *pn, uint32_t off, void *ctx) {
  HavocNameArrays *a = (HavocNameArrays *)ctx;
  if (strcmp(pc, "ArrayProperty"))
    return;
  bool perm = strstr(pn, "Permanent") != nullptr;
  *(void **)(parms + off) = perm ? (void *)a->permanent : (void *)a->active;
  *(int32_t *)(parms + off + 8) = perm ? a->nPermanent : a->nActive;
  *(int32_t *)(parms + off + 12) = perm ? a->nPermanent : a->nActive;
}

// Picks the wave's modifiers and tells every client.
static void HavocStartWaveModifiers(uint8_t *gs, int wave) {
  g_hvcActiveMods[0] = g_hvcActiveMods[1] = -1;
  // The first wave plays without modifiers (2026-10-29). PS4 patch 4's notes:
  // "Resolved an issue where Wave Modifiers in Havoc would not begin until
  // Wave 5 instead of the intended Wave 2". Every DN_HavocModifiers_DT row has
  // m_minWave 1 and this director numbers waves from 1 (the game state's wave
  // index it writes, which the horde manager's loop also uses), so the rows
  // alone put modifiers on wave 1 (live 2026-10-22: two on wave 1). GUESS: the
  // original picked a wave's modifiers when the previous one ended, so there
  // were none before the first.
  if (wave <= 1) {
    Logf("havoc: wave %d -- no wave modifiers (they begin at wave 2)", wave);
  } else if (HavocIsBossWave(wave)) {
    g_hvcActiveMods[0] = HavocModifierIndex(L"BossWave");
  } else {
    // One modifier up to wave 6, two from wave 7 (2026-12-22): the ruleset's
    // m_waveModifierImpactSetup allows impact 1 on waves 1-6 and 2 from wave 7,
    // and every modifier row has impact 1. GUESS: that "impact" is a budget the
    // wave's modifiers add up to.
    for (int slot = 0; slot < (wave < 7 ? 1 : 2); ++slot) {
      int total = 0;
      int ok[64], nok = 0;
      for (int i = 0; i < kHavocModifierCount && nok < 64; ++i) {
        const HavocModifier &m = kHavocModifiers[i];
        if (m.team == 'N' || m.weight <= 0 || wave < m.minWave || (m.maxWave >= 0 && wave > m.maxWave))
          continue;
        bool clash = false;
        for (int s = 0; s < slot; ++s) {
          int c = g_hvcActiveMods[s];
          if (c == i || (c >= 0 && (HavocListHas(kHavocModifiers[c].excludes, m.id) ||
                                    HavocListHas(m.excludes, kHavocModifiers[c].id))))
            clash = true;
        }
        if (!clash)
          ok[nok++] = i, total += m.weight;
      }
      if (total <= 0)
        break;
      int r = (int)(HavocRand() % (uint32_t)total);
      for (int k = 0; k < nok; ++k)
        if ((r -= kHavocModifiers[ok[k]].weight) < 0) {
          g_hvcActiveMods[slot] = ok[k];
          break;
        }
    }
  }
  g_hvcModWave = wave;
  InterlockedIncrement(&g_hvcModGen);
  HavocNameArrays a = {};
  for (int s = 0; s < 2; ++s) {
    const wchar_t *id = g_hvcActiveMods[s] >= 0 ? kHavocModifiers[g_hvcActiveMods[s]].id : L"NoModifier";
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&a.active[a.nActive++], id, 1);
  }
  for (int i = 0; i < kHavocEnemyBoostCount && a.nPermanent < 64; ++i)
    if (kHavocEnemyBoosts[i].wave <= wave)
      ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&a.permanent[a.nPermanent++], kHavocEnemyBoosts[i].id, 1);
  bool sent = CallNamed(gs, L"ClientUpdateActiveWaveModifier", FillModifierArrays, &a);
  Logf("havoc: wave %d modifiers %ls / %ls, %d permanent enemy modifier(s)%s", wave,
       g_hvcActiveMods[0] >= 0 ? kHavocModifiers[g_hvcActiveMods[0]].id : L"NoModifier",
       g_hvcActiveMods[1] >= 0 ? kHavocModifiers[g_hvcActiveMods[1]].id : L"NoModifier", a.nPermanent,
       sent ? "" : " -- ClientUpdateActiveWaveModifier NOT FOUND");
}

// UYFeatsComponent +0x1A9: the ship has entered the match, so a feat switches
// on when it is added (0x337960; before that it only sits in the list). The
// game sets it in 0x3541F0, for a ship WITH a player state. Havoc's enemies
// have none, so every wave modifier and permanent boost was added to them and
// never switched on (smoke host 2026-12-22: max health 30000 before and after
// HVC_PEM_EnemyHealthBoost5). Offset: OFF_FEATS_ENTERED_MATCH.
// Every feat of a ";" list, one call each.
static int HavocForEachFeat(const wchar_t *list, void *comp, bool add, const char *what, void *pawn) {
  int done = 0;
  uint8_t *entered = (uint8_t *)comp + OFF_FEATS_ENTERED_MATCH;
  if (add && !HavocPawnIsPlayer(pawn) && IsReadable(entered, 1) && !*entered) {
    *entered = 1;
    static int s_on = 0;
    if (s_on++ < 10)
      Logf("havoc: feats switched on for %s %p (max health %.0f)", ClassNameOf(pawn), pawn, HavocMaxHealth(pawn));
  }
  wchar_t buf[128];
  for (const wchar_t *p = list; p && *p;) {
    const wchar_t *e = wcschr(p, L';');
    size_t len = e ? (size_t)(e - p) : wcslen(p);
    if (len > 0 && len < 128) {
      memcpy(buf, p, len * sizeof(wchar_t));
      buf[len] = 0;
      FNameMin name{};
      ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&name, buf, 1);
      bool ok = true, second = false;
      __try {
        if (add && !wcsncmp(buf, L"HVC_PEM_", 8))
          ok = HavocAddStackingFeat(comp, *(uint64_t *)&name, &second);
        else if (add)
          ok = ((tAddFeat)(g_base + RVA_FEATS_ADD_FEAT))(comp, *(uint64_t *)&name);
        else
          ((tRemoveFeat)(g_base + RVA_FEATS_REMOVE_FEAT))(comp, *(uint64_t *)&name);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
      }
      static int s_logged = 0;
      if (s_logged++ < 60 || !ok)
        Logf("havoc: %s feat %ls %s %s %p -> %s%s (max health %.0f)", what, buf, add ? "on" : "off", ClassNameOf(pawn),
             pawn, ok ? "ok" : "FAILED", second ? ", stacked" : "", HavocMaxHealth(pawn));
      ++done;
    }
    p = e ? e + 1 : nullptr;
  }
  return done;
}

// Puts the wave's modifiers and the permanent enemy modifiers on every ship
// that does not have them yet (new enemies, respawned players). Each director
// tick, so a ship spawned mid-wave is covered within a second.
static bool HavocPawnIsPlayer(void *pawn) {
  uint8_t *ctrl = IsReadable((uint8_t *)pawn + OFF_PAWN_CONTROLLER, 8) ? *(uint8_t **)((uint8_t *)pawn + OFF_PAWN_CONTROLLER) : nullptr;
  return ctrl && IsReadable(ctrl, sizeof(UObjectMin)) && ClassChainContains((UObjectMin *)ctrl, "PlayerController");
}
// A recorded ship that still exists: its feats component is still owned by it
// and it is a living YPawn. A destroyed ship's memory gets reused (live log
// 2026-10-19: AddFeat "on None" / on a weapon actor -> FAILED), so all three.
#define RVA_SHIP_LIST 0x3E0E848      // TArray<YPawn*> of every ship (count at +8)
// A ship leaves this list in its Destroyed() (0x575970), while its memory and
// class are still intact: without this test a destroyed ship passed, and its
// freed feats were read (Turbo smoke host 2026-12-22, crash after TE's round
// reset removed 16 bots).
static bool ShipInPlay(void *pawn) {
  void **ships = *(void ***)(g_base + RVA_SHIP_LIST);
  int n = *(int32_t *)(g_base + RVA_SHIP_LIST + 8);
  if (!ships || n <= 0 || n > 512 || !IsReadable(ships, (size_t)n * 8))
    return false;
  for (int i = 0; i < n; ++i)
    if (ships[i] == pawn)
      return true;
  return false;
}
static bool HavocLiveShip(const FeatsByPawn &e) {
  if (!e.pawn || !ShipInPlay(e.pawn) || !IsReadable(e.comp, OFF_COMPONENT_OWNER + 8) || *(void **)((uint8_t *)e.comp + OFF_COMPONENT_OWNER) != e.pawn)
    return false;
  uint8_t *pw = (uint8_t *)e.pawn;
  return IsReadable(pw + OFF_PAWN_STATE, 1) && pw[OFF_PAWN_STATE] != 2 && pw[OFF_PAWN_STATE] != 3 &&
         ClassChainContains((UObjectMin *)pw, "YPawn");
}
static void HavocApplyModifiers() {
  LONG gen = g_hvcModGen;
  for (FeatsByPawn &e : g_featsByPawn) {
    if (!HavocLiveShip(e))
      continue;
    uint8_t *ctrl = IsReadable((uint8_t *)e.pawn + OFF_PAWN_CONTROLLER, 8) ? *(uint8_t **)((uint8_t *)e.pawn + OFF_PAWN_CONTROLLER) : nullptr;
    if (!ctrl)
      continue; // not possessed yet: its side is not known
    bool player = HavocPawnIsPlayer(e.pawn);
    if (e.modGen != gen) {
      e.modGen = gen;
      for (int s = 0; s < 2; ++s) {
        e.modsOn[s] = -1;
        int m = g_hvcActiveMods[s];
        if (m < 0)
          continue;
        char t = kHavocModifiers[m].team;
        if (t == 'A' || (t == 'P' && player) || (t == 'E' && !player)) {
          HavocForEachFeat(kHavocModifiers[m].feats, e.comp, true, "wave modifier", e.pawn);
          e.modsOn[s] = m;
        }
      }
    }
    if (!player)
      for (; e.permApplied < kHavocEnemyBoostCount && kHavocEnemyBoosts[e.permApplied].wave <= g_hvcModWave; ++e.permApplied)
        HavocForEachFeat(kHavocEnemyBoosts[e.permApplied].feat, e.comp, true, "permanent enemy modifier", e.pawn);
  }
}
// At a wave's end the wave modifiers come off every ship that has them.
static void HavocEndWaveModifiers() {
  for (FeatsByPawn &e : g_featsByPawn) {
    if (!HavocLiveShip(e)) {
      e.modsOn[0] = e.modsOn[1] = -1;
      continue;
    }
    for (int s = 0; s < 2; ++s)
      if (e.modsOn[s] >= 0) {
        HavocForEachFeat(kHavocModifiers[e.modsOn[s]].feats, e.comp, false, "wave modifier", e.pawn);
        e.modsOn[s] = -1;
      }
  }
  g_hvcActiveMods[0] = g_hvcActiveMods[1] = -1;
  InterlockedIncrement(&g_hvcModGen);
}

// ---------------------------------------------------------------------------
// Havoc game over (stage 2). PlayersWin / PlayersLose are compiled out (empty
// thunk 0x74C640). PVE_HordeManager_BP calls PlayersWin 4 s after the last
// wave of Waves when the map has no WaveToLoopBackTo; Havoc maps loop
// (SetWaveIndex back to that wave), so a run ends only when it is lost.
// Nothing in the cooked BPs calls PlayersLose: the rule was server code.
// YHavocHUDTeamInfo carries m_eliminated per player, and the team refills
// respawns only after a wave (m_refillPlayerTeamRespawnsAfterWave = 1,
// m_respawnsToRefill = 0): a ship lost during a wave is out until it ends.
// GUESS: the run is lost when no connected player has a living ship for 3 s
// during a wave. Respawns during a wave are NOT blocked yet (the host's
// respawn request is not traced), so in a group a destroyed player can come
// back early; solo, the rule is exact.
//
// At game over the director: EnterNewState(GameOver) (GameState_Havoc_BP plays
// its outro), reports each player's run to mmogbrain (GET /battle/havoc: the
// run's score is the team's total XP, m_totalXP -- YEOMHavocProgressionData
// m_teamTotalXP), sends the answer to the player's client --
// AYPlayerReplicationInfo_Havoc::ClientUpdateHighscore(lifetimePlayerScore,
// weeklyPlayerScore, matchScore) and ClientUpdateWeeklyScoreResetTime -- which
// the end-of-match screen reads (+0xA4C / +0xA48 / +0xA44 / +0xA58, 0x449470;
// it waits while +0xA44 is -1), marks the player's Havoc EOM data finalized
// (m_isInEndOfMatchDataFinalized, the byte AYPlayerController_Havoc::
// IsInEndOfMatchDataFinalized 0x401D20 checks), and ends the match 6 s later
// through EndMatch (vtable +0x668) with the enemy team as the winner.

static int64_t HavocField(const char *body, const char *key) {
  char k[32];
  _snprintf_s(k, sizeof k, _TRUNCATE, "%s=", key);
  for (const char *p = body; p && *p;) {
    if (!strncmp(p, k, strlen(k)))
      return _atoi64(p + strlen(k));
    p = strchr(p, '\n');
    if (p)
      ++p;
  }
  return -1;
}
struct HavocHighscore { int32_t lifetime, weekly, match; int64_t reset; };
static void FillHighscore(uint8_t *parms, const char *pc, const char *pn, uint32_t off, void *ctx) {
  HavocHighscore *h = (HavocHighscore *)ctx;
  if (!strcmp(pn, "lifetimePlayerScore"))
    *(int32_t *)(parms + off) = h->lifetime;
  else if (!strcmp(pn, "weeklyPlayerScore"))
    *(int32_t *)(parms + off) = h->weekly;
  else if (!strcmp(pn, "matchScore"))
    *(int32_t *)(parms + off) = h->match;
  else if (!strcmp(pn, "weeklyScoreResetTime")) {
    if (!strcmp(pc, "Int64Property"))
      *(int64_t *)(parms + off) = h->reset;
    else
      *(int32_t *)(parms + off) = (int32_t)h->reset;
  }
}

static void HavocReportRuns(uint8_t *gs) {
  int score = *(int32_t *)(gs + OFF_HVC_GS_TOTAL_XP);
  int waves = *(int32_t *)(gs + OFF_HVC_GS_WAVES_REACHED);
  char match[96];
  if (!MatchIDFromCommandLine(match, sizeof match)) {
    Logf("havoc: game over -- no -MatchID= on the command line; runs not reported");
    return;
  }
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(gs, pcs, 16);
  for (int i = 0; i < npc; ++i) {
    uint8_t *pri = *(uint8_t **)(pcs[i] + OFF_PC_PLAYER_STATE);
    char pid[80];
    if (!PlayerPIDForController(pcs[i], pid, sizeof pid) && !RememberedControllerPID(pcs[i], pid, sizeof pid)) {
      Logf("havoc: game over -- controller %p has no DNPID; run not reported", pcs[i]);
      continue;
    }
    char path[512], body[1024];
    _snprintf_s(path, sizeof path, _TRUNCATE, "/battle/havoc?match=%s&pid=%s&score=%d&waves=%d", match, pid, score, waves);
    bool ok = HttpGetLoopback(path, body, sizeof body);
    HavocHighscore h = {0, 0, score, 0};
    if (ok) {
      int64_t v;
      if ((v = HavocField(body, "lifetime")) >= 0) h.lifetime = (int32_t)v;
      if ((v = HavocField(body, "weekly")) >= 0) h.weekly = (int32_t)v;
      if ((v = HavocField(body, "reset")) >= 0) h.reset = v;
    }
    bool sentScore = CallNamed(pri, L"ClientUpdateHighscore", FillHighscore, &h);
    bool sentReset = CallNamed(pri, L"ClientUpdateWeeklyScoreResetTime", FillHighscore, &h);
    int fin = PropOffset((UObjectMin *)pri, "m_isInEndOfMatchDataFinalized");
    if (fin > 0 && IsReadable(pri + fin, 1))
      pri[fin] = 1;
    for (char *c = body; *c; ++c)
      if (*c == '\n') *c = ' ';
    Logf("havoc: game over -- %s score %d waves %d -> %s%s; highscore sent %d, reset sent %d, EOM finalized byte +0x%X",
         pid, score, waves, ok ? "mmogbrain: " : "mmogbrain UNREACHABLE", ok ? body : "", sentScore, sentReset, fin);
  }
}

// Living ships of connected players; -1 when there is no connected player or
// one of them has not had a living ship yet this run (still choosing one, or
// in the orbit intro) -- the run cannot be lost before everyone is in.
static void *g_hvcSeenAlive[16];
static bool HavocCapitalUp(uint8_t *pawn);
static uint8_t *g_hvcGs = nullptr;
static int HavocPlayersAlive(uint8_t *gs, int *humansOut) {
  g_hvcGs = gs;
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(gs, pcs, 16), alive = 0;
  bool allSeen = true;
  *humansOut = npc;
  for (int i = 0; i < npc; ++i) {
    uint8_t *pawn = IsReadable(pcs[i] + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(pcs[i] + OFF_CONTROLLER_PAWN) : nullptr;
    bool up = HavocCapitalUp(pawn);
    int slot = -1, freeSlot = -1;
    for (int k = 0; k < 16; ++k) {
      if (g_hvcSeenAlive[k] == pcs[i])
        slot = k;
      else if (!g_hvcSeenAlive[k] && freeSlot < 0)
        freeSlot = k;
    }
    if (up) {
      ++alive;
      if (slot < 0 && freeSlot >= 0)
        g_hvcSeenAlive[freeSlot] = pcs[i];
    } else if (slot < 0)
      allSeen = false;
  }
  return npc && allSeen ? alive : -1;
}

// ---------------------------------------------------------------------------
// Havoc respawn blocking (stage 3; dn_host_no_havoc_respawn_block.txt turns it
// off). A ship lost during a wave stays out until the wave ends:
// YHavocHUDTeamInfo m_eliminated, m_refillPlayerTeamRespawnsAfterWave 1 with
// m_respawnsToRefill 0. The gate: AYPlayerController::SpawnPlayer (0x5998A0)
// first asks the game mode (vtable +0x870 -- on GameMode_Havoc_BP 0x368380,
// read live 2026-10-19: allowed while the player's respawn count is under
// gm+0x6A4, 0 = unlimited) and returns WITHOUT spawning, leaving the pending
// flag PC +0xB88 set, when it says no. Nothing retries, so at the wave's end
// the director calls SpawnPlayer for every eliminated player still pending.
// GUESS: a player is eliminated when their ship is destroyed while a wave is
// in progress; one destroyed between waves respawns at once.
//
// Fighters while eliminated (2026-10-29; dn_host_no_havoc_jets.txt goes back
// to holding the respawn). The respawn is not held any more: an eliminated
// player flies a fighter jet until the wave ends, then gets the capital ship
// back. Evidence:
//   - GameState_Havoc_BP sets m_respawnFighterLoadoutFilter =
//     VH_LoadoutFilter_Jets_DA (as TE's game state does).
//   - The team respawn pool: every Havoc map's PVE_HordeManager_BP sets
//     m_maxPlayerTeamRespawns = 0 for Recruit, Veteran and Legendary
//     (HVC_Map1_P / HVC_Map2_P, YHordeModeRuleSet); the game state's
//     m_playerTeamRespawnsLeft (+0x1EA8) was server-managed (constructor -1,
//     no other writer in the exe).
//   - The game state's own rule (GameState_Havoc vtable 0x2E9C9A0 +0x798,
//     0x378670): while the match runs and m_playerTeamRespawnsLeft is 0, the
//     player's loadout filter becomes m_respawnFighterLoadoutFilter (gs+0x1E50),
//     else the Havoc filter (gs+0x2010). Only ReadyForJoining calls it (late
//     joiners); the same rule at death time went with the server code.
//   - Nothing in the exe reads m_canPlayersRespawnAsCapitalShipsAfterWave
//     (gm+0xA50, 0) or m_refillPlayerTeamRespawnsAfterWave (+0xA51, 1).
// So: a capital ship (EYShipClass 1..15) lost during a wave puts the jets
// filter on the player (SetLoadoutsFilter 0x35B090, as TE does) and the
// respawn goes through; at the wave's end the Havoc filter and the capital
// loadout come back and ReplaceShipWithActiveLoadoutForNewRound (0x590B80)
// swaps the fighter for it. The run is lost when no player has a living
// CAPITAL ship. GUESS: the capital ship returns at every wave end (the flag
// names say the pool refills after a wave, its size 0 says nothing returns
// during one).
#define RVA_GM_SPAWN_GATE 0x368380
#define RVA_SET_LOADOUTS_FILTER 0x35B090
#define RVA_REPLACE_SHIP_NEW_ROUND 0x590B80
typedef uint32_t(__fastcall *tSpawnGate)(void *gm, void *pc);
typedef void(__fastcall *tSetLoadoutsFilter)(void *mgr, void *filter);
typedef void(__fastcall *tPcVoid)(void *pc);
static tSpawnGate g_origSpawnGate = nullptr;
static void *volatile g_hvcEliminated[16];
static void *g_hvcCapital[16];  // the eliminated player's capital loadout
// g_hvcGs: the Havoc game state, for the filters (set by HavocPlayersAlive)

static bool HavocJetsOn() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_HAVOC_JETS", "dn_host_no_havoc_jets.txt") ? 0 : 1;
  return s_on == 1;
}
static void *HavocGsFilter(const char *name) {
  if (!g_hvcGs)
    return nullptr;
  int off = PropOffset((UObjectMin *)g_hvcGs, name);
  return off > 0 ? *(void **)(g_hvcGs + off) : nullptr;
}
static void HavocLogFilters() {
  static uint8_t *s_logged = nullptr;
  if (!g_hvcGs || s_logged == g_hvcGs || !HavocJetsOn())
    return;
  s_logged = g_hvcGs;
  void *jets = HavocGsFilter("m_respawnFighterLoadoutFilter"), *def = HavocGsFilter("m_defaultLoadoutsFilter");
  Logf("havoc: fighters while eliminated ON -- jets filter %s (+0x%X), Havoc filter %s (+0x%X)",
       jets ? NameText(((UObjectMin *)jets)->Name) : "NONE", PropOffset((UObjectMin *)g_hvcGs, "m_respawnFighterLoadoutFilter"),
       def ? NameText(((UObjectMin *)def)->Name) : "NONE", PropOffset((UObjectMin *)g_hvcGs, "m_defaultLoadoutsFilter"));
}
// A player ship that counts: alive and a capital ship, not a respawn jet.
static bool HavocCapitalUp(uint8_t *pawn) {
  return pawn && IsReadable(pawn + OFF_PAWN_STATE, 1) && pawn[OFF_PAWN_STATE] != 2 && pawn[OFF_PAWN_STATE] != 3 &&
         ClassChainContains((UObjectMin *)pawn, "YPawn") &&
         (!HavocJetsOn() || (pawn[OFF_PAWN_SHIP_CLASS] >= 1 && pawn[OFF_PAWN_SHIP_CLASS] <= 15));
}

static bool HavocRespawnBlockOn() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_HAVOC_RESPAWN_BLOCK", "dn_host_no_havoc_respawn_block.txt") ? 0 : 1;
  return s_on == 1;
}
static bool HavocIsEliminated(void *pc) {
  for (void *e : g_hvcEliminated)
    if (e && e == pc)
      return true;
  return false;
}

static uint32_t __fastcall HookSpawnGate(void *gm, void *pc) {
  if (pc && HavocIsEliminated(pc) && HavocJetsOn()) {
    // Respawn as a fighter: the filter is put back on first (in TE it held
    // for one respawn only, the capital ship came back after a lost jet).
    __try {
      uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pc);
      void *jets = HavocGsFilter("m_respawnFighterLoadoutFilter");
      if (mgr && jets)
        ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, jets);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return g_origSpawnGate(gm, pc);
  }
  if (pc && HavocIsEliminated(pc)) {
    static void *s_lastLogged = nullptr;
    if (s_lastLogged != pc) {
      s_lastLogged = pc;
      Logf("havoc: respawn of %p held -- eliminated until the wave ends", pc);
    }
    return 0;
  }
  return g_origSpawnGate(gm, pc);
}

// During a wave: a player seen with a living ship who now has none is out.
static void HavocTrackEliminations(uint8_t *gs) {
  HavocLogFilters();
  if (!HavocRespawnBlockOn())
    return;
  uint8_t *pcs[16];
  int npc = HavocHumanPCs(gs, pcs, 16);
  for (int i = 0; i < npc; ++i) {
    uint8_t *pawn = IsReadable(pcs[i] + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(pcs[i] + OFF_CONTROLLER_PAWN) : nullptr;
    bool up = HavocCapitalUp(pawn);
    bool seen = false;
    for (void *s : g_hvcSeenAlive)
      seen |= s == pcs[i];
    if (up || !seen || HavocIsEliminated(pcs[i]))
      continue;
    for (int k = 0; k < 16; ++k)
      if (!g_hvcEliminated[k]) {
        g_hvcEliminated[k] = pcs[i];
        if (!HavocJetsOn()) {
          Logf("havoc: %p eliminated -- ship lost during the wave, no respawn until it ends", pcs[i]);
          break;
        }
        uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pcs[i]);
        void *jets = HavocGsFilter("m_respawnFighterLoadoutFilter");
        g_hvcCapital[k] = mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
        if (mgr && jets)
          ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, jets);
        Logf("havoc: %p eliminated -- capital ship lost during the wave: fighters until it ends (jets filter %p, "
             "capital loadout %p)", pcs[i], jets, g_hvcCapital[k]);
        break;
      }
  }
}

// At the wave's end: everyone is back in; held spawns go through now.
static void HavocReleaseEliminated() {
  for (int k = 0; k < 16; ++k) {
    void *pc = g_hvcEliminated[k];
    void *capital = g_hvcCapital[k];
    g_hvcEliminated[k] = nullptr;
    g_hvcCapital[k] = nullptr;
    if (!pc || !IsReadable((uint8_t *)pc + OFF_PC_SPAWN_PENDING, 1))
      continue;
    uint8_t *p = (uint8_t *)pc;
    void *pawn = IsReadable(p + OFF_CONTROLLER_PAWN, 8) ? *(void **)(p + OFF_CONTROLLER_PAWN) : nullptr;
    bool pending = p[OFF_PC_SPAWN_PENDING] != 0;
    if (HavocJetsOn()) {
      __try {
        uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pc);
        if (mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8)) {
          ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, HavocGsFilter("m_defaultLoadoutsFilter"));
          if (capital && *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) != capital)
            ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, capital, 1);
        }
        if (pending)
          ((tSpawnPlayer)(g_base + RVA_SPAWN_PLAYER))(pc);
        else
          ((tPcVoid)(g_base + RVA_REPLACE_SHIP_NEW_ROUND))(pc);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("havoc: EXCEPTION giving %p its capital ship back", pc);
      }
      void *now = IsReadable(p + OFF_CONTROLLER_PAWN, 8) ? *(void **)(p + OFF_CONTROLLER_PAWN) : nullptr;
      Logf("havoc: %p back in a capital ship -- %s (ship %p -> %p, %s)", pc,
           pending ? "respawn pending, spawned" : "fighter replaced", pawn, now, now ? ClassNameOf(now) : "none");
      continue;
    }
    if (pending) {
      __try {
        ((tSpawnPlayer)(g_base + RVA_SPAWN_PLAYER))(pc);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        Logf("havoc: EXCEPTION releasing the held respawn of %p", pc);
      }
    }
    void *now = IsReadable(p + OFF_CONTROLLER_PAWN, 8) ? *(void **)(p + OFF_CONTROLLER_PAWN) : nullptr;
    Logf("havoc: %p back in -- %s (ship %p -> %p)", pc,
         pending ? "held respawn released" : "no respawn was requested yet", pawn, now);
  }
}

// ---------------------------------------------------------------------------
// Team Elimination rounds. Added 2026-10-25.
//
// The rules, from the game's own text (en DreadGame.locres): "Team Elimination
// is played in rounds. The first team to win 2 rounds wins the match." and "The
// team that won the previous round keeps the same ships." A destroyed ship is
// out until the next round; its captain flies a fighter meanwhile -- the game
// state's m_respawnFighterLoadoutFilter is the jets filter
// (GameState_TE_BP: VH_LoadoutFilter_Jets_DA), and the 2015 previews describe
// the same.
//
// Why the mod has to run them (verified in the exe, 2026-10-25):
//   - YGameMode_TeamElimination (ctor 0x362790, vtable 0x2E9FBE8, parent TDM
//     0x362560) overrides NOTHING it inherits but the destructor; its 29 new
//     virtuals (+0x9D8..+0xAB8) are stubs and getters of at most 120 bytes,
//     and nothing calls them. Its settings m_numberOfRoundsToWin +0xA50,
//     m_maxRoundTime +0xA54, m_postRoundInitialDelay +0xA58,
//     m_postRoundDuration +0xA5C, m_preRoundStartDuration +0xA60 (registration
//     offsets) are read by no code; GameInfo_TE_BP sets only m_maxRoundTime 11.
//     So a TE match was a 20-minute deathmatch (measured: 41 matches averaging
//     9.9 min, the long ones ending at ~22).
//   - YGameState_TE (ctor 0x389300, vtable 0x2EC2F08) and the client side ARE
//     here: m_rounds +0x1E28 (TArray of 0x18-byte rounds: +0 number, +4 winner
//     team, +8 an array -- read by 0x3A08C0 and 0x369BB0),
//     m_IsPerformingRoundTransition +0x1E90 (0x3A2440 reads it),
//     m_respawnFighterLoadoutFilter +0x1E98, and the controller RPCs (impls on
//     the PC vtable 0x2EF6670; CORRECTED 2026-10-26, first read one slot off
//     from 0x2EF6678): ClientPostRoundEnd (+0xF68, 0x573B40, no parameters:
//     clears the loadout filter, shows the last round's result from m_rounds
//     against the player's team), ClientPreRoundStart(preRoundStartDuration)
//     (+0xF60, 0x573CD0, timer at pc+0xC3C), ClientNewRoundStarts(roundNumber,
//     serverLateJoinState) (+0xF58, 0x573970: respawn step unless state 2),
//     ClientRespawnTeamElimination(respawnTime) (+0xF78, 0x573E10).
//   - The fighter switch is native: SetLoadoutsFilter 0x35B090 (manager,
//     filter) adds the filter's loadouts and activates the first allowed one
//     when the active loadout is not; a null filter clears it (0x33CF50). The
//     game state applies TE's jets filter itself only to late joiners
//     (0x3A2440, vtable +0x798, from AYPlayerController::ReadyForJoining).
//   - New round: AYPlayerController::ReplaceShipWithActiveLoadoutForNewRound,
//     body 0x590B80, puts the player back in a ship of their active loadout.
//
// What runs here, on the game-mode timer: a round ends when one team has no
// capital ship left (EYShipClass 1..15 in the global ship list 0x3E0E848;
// respawn jets are 16+), or at the round time limit; the round is recorded in
// m_rounds, the clients get ClientPostRoundEnd, then ClientPreRoundStart, then
// everyone is put back in a ship (bots refill through the spawner) and
// ClientNewRoundStarts; at 2 round wins the winner is set and the match ends.
// A human whose capital ship is destroyed during a round gets the jets filter.
//
// GUESSES, marked where used: m_maxRoundTime in minutes (as m_maxMatchTime 20
// is); round timeout winner = more capital ships left, equal = draw; the post-
// and pre-round durations (8 s, 10 s) when the game mode's are 0; every round
// starts with full teams of new ships (see "round reset" below); RPC parameter
// meanings (times in seconds).
// NOT verified against a live client.
#define OFF_GS_TE_ROUNDS 0x1E28
#define TE_ROUND_SIZE 0x18
#define OFF_GS_TE_TRANSITION 0x1E90
#define OFF_GS_TE_FIGHTER_FILTER 0x1E98
#define OFF_GM_TE_ROUNDS_TO_WIN 0xA50
#define OFF_GM_TE_MAX_ROUND_TIME 0xA54
#define OFF_GM_TE_POST_ROUND 0xA5C
#define OFF_GM_TE_PRE_ROUND 0xA60
#define RVA_SET_LOADOUTS_FILTER 0x35B090
#define RVA_REPLACE_SHIP_NEW_ROUND 0x590B80
#define RVA_FMEMORY_FREE 0xBFC9C0
#define TE_ROUNDS_TO_WIN_TEXT 2      // "The first team to win 2 rounds wins the match."
typedef void(__fastcall *tSetLoadoutsFilter)(void *mgr, void *filter);
typedef void(__fastcall *tPcVoid)(void *pc);
typedef void(__fastcall *tFMemoryFree)(void *p);

enum { TE_WAIT, TE_ROUND, TE_POST, TE_PRE, TE_DONE };
struct TeElim {
  void *pc;
  void *capital; // the active loadout when the capital ship was lost
  int cls;       // its ship class
};
struct TeKeep {
  void *pc;
  void *loadout; // the round winner's ship, kept for the next round
};
struct TeHudRow {
  void *pri;
  int cls;  // the last capital class seen
  bool had; // had a capital ship this round
};
struct TeKills {
  void *pri;
  int kills;     // enemy capital ships destroyed this round
  int lastStand; // of those, while the last ship of their team
};
struct TeMatch {
  void *gm;
  int phase, round, wins[2], rule;
  DWORD phaseAt;
  bool seen[2]; // each team had a capital ship this round
  TeElim elim[16];
  TeKeep keep[16];
  void *ready[16]; // humans who readied up between rounds
  int numReady;
  TeHudRow hud[32];
  int lastWinner;
  bool postPending, endPending; // ClientPostRoundEnd (and the match end) wait one tick for m_rounds
  int peak[2];      // most capital ships each team had at once this round
  void *lastKiller; // the player whose kill was the round's last (null: a bot's)
  TeKills kills[16];
  int refilled, keptShips;
};
static TeMatch g_te = {};

static uint8_t *TeGameState(uint8_t *gm) {
  if (!gm || !IsReadable(gm + OFF_GM_GAMESTATE, 8))
    return nullptr;
  uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
  if (!gs || !IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) || gs[OFF_GS_GAME_MODE_TYPE] != YGMT_TEAM_ELIMINATION ||
      !IsReadable(gs + OFF_GS_TE_ROUNDS, OFF_GS_TE_FIGHTER_FILTER + 8 - OFF_GS_TE_ROUNDS))
    return nullptr;
  return gs;
}

// Capital ships alive per team, from the global ship list.
static void TeCountShips(int alive[2], void *except = nullptr) {
  alive[0] = alive[1] = 0;
  uint8_t *base = (uint8_t *)g_base;
  if (!IsReadable(base + RVA_SHIP_LIST, 16))
    return;
  void **arr = *(void ***)(base + RVA_SHIP_LIST);
  int n = *(int32_t *)(base + RVA_SHIP_LIST + 8);
  if (n <= 0 || n > 512 || !IsReadable(arr, (size_t)n * 8))
    return;
  for (int i = 0; i < n; ++i) {
    uint8_t *p = (uint8_t *)arr[i];
    if (!p || p == except || !IsReadable(p + OFF_SHIP_TEAM, 1) || !IsReadable(p + OFF_PAWN_STATE, 1))
      continue;
    int cls = p[OFF_PAWN_SHIP_CLASS], team = ShipTeam(p);
    if (cls < 1 || cls > 15 || !team || p[OFF_PAWN_STATE] == 2 || p[OFF_PAWN_STATE] == 3)
      continue;
    alive[team - 1]++;
  }
}

// Connected human controllers, from the game state's PlayerArray.
static int TeHumanPCs(uint8_t *gs, uint8_t **out, int max) {
  if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return 0;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return 0;
  int n = 0;
  for (int i = 0; i < count && n < max; ++i) {
    uint8_t *pri = arr[i];
    if (!IsReadable(pri, OFF_ACTOR_OWNER + 8))
      continue;
    uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
    if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
        !*(void **)(pc + OFF_PC_NETCONNECTION) || *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) != pri)
      continue;
    out[n++] = pc;
  }
  return n;
}

// ---------------------------------------------------------------------------
// Network quality per player, once a minute (operator 2026-11-03: an
// Onslaught match "was a bit laggy in the later stage"; host and client both
// held ~60 fps, and nothing in the logs measured the network).
//
// UNetConnection::Tick (0x1A71830-, the UE 4.13 code) ends each stat period
// (StatPeriod +0x348, ~1 s; StatUpdateTime +0x340) with AvgLag = LagAcc /
// LagCount (+0x350 = +0x354 / +0x35C, seconds, round trip), the per-second
// rates (+0x394 InBytesPerSecond, +0x398 OutBytesPerSecond, from InBytes
// +0x384 / OutBytes +0x388) and then zeroes InPackets +0x38C, OutPackets
// +0x390, InPacketsLost +0x3A4 and OutPacketsLost +0x3A8 (offsets from the
// disassembly). So the counters are read just before the call and kept when
// the period ended in it. Same game thread as the game-mode timer.
#define RVA_NETCONN_TICK 0x1A71830
#define OFF_NC_STAT_UPDATE_TIME 0x340
#define OFF_NC_AVG_LAG 0x350
#define OFF_NC_IN_PACKETS 0x38C
#define OFF_NC_OUT_PACKETS 0x390
#define OFF_NC_IN_BPS 0x394
#define OFF_NC_OUT_BPS 0x398
#define OFF_NC_IN_LOST 0x3A4
#define OFF_NC_OUT_LOST 0x3A8
#define NET_STATS_PERIOD_MS 60000

struct NetStat {
  void *conn;
  int64_t inPk, outPk, inLost, outLost, inBps, outBps;
  int periods, worstLostPeriod;
  float lagSum, lagMax;
};
static NetStat g_netStats[32];

typedef void(__fastcall *tNetConnTick)(void *conn);
static tNetConnTick g_origNetConnTick = nullptr;

static void __fastcall HookNetConnTick(void *conn) {
  uint8_t *c = (uint8_t *)conn;
  double before = 0;
  int32_t inPk = 0, outPk = 0, inLost = 0, outLost = 0;
  bool ok = false;
  __try {
    before = *(double *)(c + OFF_NC_STAT_UPDATE_TIME);
    inPk = *(int32_t *)(c + OFF_NC_IN_PACKETS);
    outPk = *(int32_t *)(c + OFF_NC_OUT_PACKETS);
    inLost = *(int32_t *)(c + OFF_NC_IN_LOST);
    outLost = *(int32_t *)(c + OFF_NC_OUT_LOST);
    ok = true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  g_origNetConnTick(conn);
  if (!ok)
    return;
  __try {
    if (*(double *)(c + OFF_NC_STAT_UPDATE_TIME) == before)
      return; // the period goes on
    NetStat *s = nullptr;
    for (NetStat &e : g_netStats)
      if (e.conn == conn) {
        s = &e;
        break;
      }
    if (!s)
      for (NetStat &e : g_netStats)
        if (!e.conn) {
          e = NetStat{};
          e.conn = conn;
          s = &e;
          break;
        }
    if (!s)
      return;
    float lag = *(float *)(c + OFF_NC_AVG_LAG);
    s->inPk += inPk;
    s->outPk += outPk;
    s->inLost += inLost;
    s->outLost += outLost;
    s->inBps += *(int32_t *)(c + OFF_NC_IN_BPS);
    s->outBps += *(int32_t *)(c + OFF_NC_OUT_BPS);
    if (inLost + outLost > s->worstLostPeriod)
      s->worstLostPeriod = inLost + outLost;
    s->lagSum += lag;
    if (lag > s->lagMax)
      s->lagMax = lag;
    s->periods++;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

static double NetPct(int64_t lost, int64_t total) { return total > 0 ? 100.0 * (double)lost / (double)total : 0.0; }

// One line per connected player: round trip (the connection's AvgLag, and the
// replicated PlayerState Ping, which UE stores as ms / 4), packets lost each
// way and bandwidth, over the last minute.
static void NetStatsTick(uint8_t *gm) {
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (!g_origNetConnTick || now - s_last < NET_STATS_PERIOD_MS)
    return;
  s_last = now;
  __try {
    uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
    uint8_t *pcs[32];
    int n = gs ? TeHumanPCs(gs, pcs, 32) : 0;
    for (int i = 0; i < n; ++i) {
      void *conn = *(void **)(pcs[i] + OFF_PC_NETCONNECTION);
      NetStat *s = nullptr;
      for (NetStat &e : g_netStats)
        if (e.conn == conn)
          s = &e;
      char pid[64];
      if (!UrlOptionForController(pcs[i], L"DNPID=", pid, sizeof pid))
        strcpy(pid, "?");
      uint8_t *pri = *(uint8_t **)(pcs[i] + OFF_PC_PLAYER_STATE);
      static int s_pingOff = -2;
      if (s_pingOff == -2 && IsReadable(pri, sizeof(UObjectMin)))
        s_pingOff = PropOffset((UObjectMin *)pri, "Ping"); // APlayerState::Ping
      int repPing = s_pingOff >= 0 && IsReadable(pri + s_pingOff, 1) ? 4 * pri[s_pingOff] : -1;
      if (!s || s->periods == 0) {
        Logf("net: %s -- no stat period completed (PlayerState ping %d ms)", pid, repPing);
        continue;
      }
      Logf("net: %s ping %d ms avg / %d ms worst (PlayerState %d ms) | lost in %lld of %lld (%.1f%%), "
           "out %lld of %lld (%.1f%%), worst second %d | %lld / %lld KB/s in / out | %d s",
           pid, (int)(1000.f * s->lagSum / s->periods), (int)(1000.f * s->lagMax), repPing,
           (long long)s->inLost, (long long)(s->inPk + s->inLost), NetPct(s->inLost, s->inPk + s->inLost),
           (long long)s->outLost, (long long)s->outPk, NetPct(s->outLost, s->outPk), s->worstLostPeriod,
           (long long)(s->inBps / s->periods / 1024), (long long)(s->outBps / s->periods / 1024), s->periods);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("net: EXCEPTION while logging");
  }
  // Start every minute afresh; a connection that is gone drops out here.
  memset(g_netStats, 0, sizeof g_netStats);
}

// RPC parameters by type, in order; the names are logged once per function.
struct TeRpcArgs {
  const wchar_t *fn;
  int32_t ints[2];
  int ni;
  bool log;
};
// Logs a function's parameters the first time it is sent.
static bool TeFirstSend(const wchar_t *fn) {
  static const wchar_t *s_logged[8];
  for (const wchar_t *&f : s_logged) {
    if (f == fn)
      return false;
    if (!f) {
      f = fn;
      return true;
    }
  }
  return false;
}
static void FillTeRpc(uint8_t *parms, const char *pc, const char *pn, uint32_t off, void *ctx) {
  TeRpcArgs *a = (TeRpcArgs *)ctx;
  if (a->log)
    Logf("te: %ls parameter %s %s at +%u", a->fn, pc, pn, off);
  int32_t v = a->ni < 2 ? a->ints[a->ni] : 0;
  a->ni++;
  if (!strcmp(pc, "IntProperty"))
    *(int32_t *)(parms + off) = v;
  else if (!strcmp(pc, "FloatProperty"))
    *(float *)(parms + off) = (float)v;
  else if (!strcmp(pc, "ByteProperty") || !strcmp(pc, "BoolProperty"))
    parms[off] = (uint8_t)v;
}
static void TeSendAll(uint8_t *gs, const wchar_t *fn, int a0, int a1) {
  uint8_t *pcs[16];
  int n = TeHumanPCs(gs, pcs, 16), ok = 0;
  for (int i = 0; i < n; ++i) {
    TeRpcArgs a = {fn, {a0, a1}, 0, i == 0 && TeFirstSend(fn)};
    ok += CallNamed(pcs[i], fn, FillTeRpc, &a) ? 1 : 0;
  }
  Logf("te: %ls(%d, %d) -> %d of %d players", fn, a0, a1, ok, n);
}

static void *TeLoadoutManager(void *pc) { return HavocLoadoutManager(pc); }

// m_rounds holds the round being PLAYED as its last entry, winner 0 until it
// ends. The game's Predator scorer (0x3EFF60, "kill the whole enemy team by
// yourself", a TE-only row) reads the last entry on every kill with no empty
// check: its +8 array (16-byte kill records, matched against the killer) is
// counted against the enemy team's size (GS +0x4F8/+0x4FC). With m_rounds
// empty it reads entry -1, 8 bytes before a null pointer -- the host crash
// "EXCEPTION_ACCESS_VIOLATION reading address 0xfffffff8" at the first
// capital-ship kill of every TE match with a scoring table (7 hosts on
// 2026-09-28/29, 2 more on 2026-10-26, each right after CaptainKill/FinalBlow).
// Every other reader checks the count (0x57CD40, 0x3A08C0, 0x369BB0). The
// kill records are not written here, so that scorer never fires (GUESS: the
// stripped game mode added them); TeOnKill awards the event instead.
// Appends a round entry (FMemory, as the engine's own arrays).
static bool TeAppendRound(uint8_t *gs, int number, int winner) {
  uint8_t **data = (uint8_t **)(gs + OFF_GS_TE_ROUNDS);
  int32_t *num = (int32_t *)(gs + OFF_GS_TE_ROUNDS + 8), *max = num + 1;
  int n = *num;
  if (n < 0 || n > 32)
    return false;
  uint8_t *nb = (uint8_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))((size_t)(n + 1) * TE_ROUND_SIZE, 0);
  if (!nb)
    return false;
  memset(nb, 0, (size_t)(n + 1) * TE_ROUND_SIZE);
  if (n && *data && IsReadable(*data, (size_t)n * TE_ROUND_SIZE))
    memcpy(nb, *data, (size_t)n * TE_ROUND_SIZE);
  uint8_t *e = nb + (size_t)n * TE_ROUND_SIZE;
  *(int32_t *)e = number;
  e[4] = (uint8_t)winner;
  uint8_t *old = *data;
  *data = nb;
  *num = n + 1;
  *max = n + 1;
  if (old)
    ((tFMemoryFree)(g_base + RVA_FMEMORY_FREE))(old);
  return true;
}

static uint8_t *TeLastRound(uint8_t *gs) {
  uint8_t *data = *(uint8_t **)(gs + OFF_GS_TE_ROUNDS);
  int n = *(int32_t *)(gs + OFF_GS_TE_ROUNDS + 8);
  if (n < 1 || n > 33 || !data || !IsReadable(data, (size_t)n * TE_ROUND_SIZE))
    return nullptr;
  return data + (size_t)(n - 1) * TE_ROUND_SIZE;
}

// Makes round `number` the open last entry of m_rounds.
static void TeOpenRound(uint8_t *gs, int number) {
  uint8_t *last = TeLastRound(gs);
  if (last && *(int32_t *)last == number)
    return;
  bool ok = TeAppendRound(gs, number, 0);
  Logf("te: round %d entry opened in m_rounds (%d entries) -- the game's Predator scorer reads it on every kill%s",
       number, *(int32_t *)(gs + OFF_GS_TE_ROUNDS + 8), ok ? "" : " -- FAILED");
}

// Writes the winner into the round's entry (appends it if it was not open).
static void TeRecordRound(uint8_t *gs, int number, int winner) {
  uint8_t *last = TeLastRound(gs);
  if (last && *(int32_t *)last == number)
    last[4] = (uint8_t)winner;
  else
    TeAppendRound(gs, number, winner);
}

static void TeForceNetUpdate(uint8_t *actor) {
  void **vt = *(void ***)actor;
  ((tActorVoidFn)vt[0x580 / 8])(actor); // AActor::ForceNetUpdate
}

static int TeSeconds(uint8_t *gm, int off, int def) {
  float v = IsReadable(gm + off, 4) ? *(float *)(gm + off) : 0.f;
  return v > 0.5f && v < 120.f ? (int)v : def;
}
static int TeRoundTimeSecs(uint8_t *gm) {
  // GUESS: minutes, as GameInfo_TE_BP's m_maxMatchTime 20 is (TE hosts end at ~20 min).
  float v = IsReadable(gm + OFF_GM_TE_MAX_ROUND_TIME, 4) ? *(float *)(gm + OFF_GM_TE_MAX_ROUND_TIME) : 0.f;
  return v > 0.5f && v < 60.f ? (int)(v * 60.f) : 11 * 60;
}

// A human's capital ship was destroyed during a round: fighters until the next.
static void TeOnShipKilled(void *gameMode, void *victimCtrl, int victimClass) {
  if (g_te.gm != gameMode || g_te.phase != TE_ROUND || victimClass < 1 || victimClass > 15)
    return;
  uint8_t *gs = TeGameState((uint8_t *)gameMode);
  uint8_t *pc = (uint8_t *)victimCtrl;
  if (!gs || !pc || !IsReadable(pc + OFF_PC_NETCONNECTION, 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
      !*(void **)(pc + OFF_PC_NETCONNECTION))
    return;
  uint8_t *mgr = (uint8_t *)TeLoadoutManager(pc);
  void *filter = *(void **)(gs + OFF_GS_TE_FIGHTER_FILTER);
  if (!mgr || !filter || !IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8))
    return;
  TeElim *slot = nullptr;
  for (auto &e : g_te.elim)
    if (e.pc == pc || (!slot && !e.pc))
      slot = &e;
  if (slot && slot->pc != pc) {
    slot->pc = pc;
    slot->capital = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
    slot->cls = victimClass;
  }
  ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, filter);
  TeRpcArgs a = {L"ClientRespawnTeamElimination", {0, 0}, 0, TeFirstSend(L"ClientRespawnTeamElimination")};
  bool sent = CallNamed(pc, a.fn, FillTeRpc, &a); // GUESS: the original sent it here
  Logf("te: round %d -- %p lost its ship (class %d): fighters until the next round (filter %p%s)", g_te.round, pc,
       victimClass, filter, sent ? ", ClientRespawnTeamElimination sent" : "");
}

static void TeRestoreShips(uint8_t *gs) {
  for (auto &e : g_te.elim) {
    if (!e.pc)
      continue;
    uint8_t *mgr = (uint8_t *)TeLoadoutManager(e.pc);
    if (mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8)) {
      ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, nullptr);
      if (e.capital && *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) != e.capital)
        ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, e.capital, 1);
    }
    e.pc = nullptr;
    e.capital = nullptr;
  }
  (void)gs;
}

static void TeResetRoundState(uint8_t *gs);
static bool TeSidesSwapped();
static void TeSendTeamInfo(uint8_t *gs, bool force);

// The HUD's "Round Time" is the match clock: the only time the TE HUD gets
// (BP_SetTime <- 0x463C40 <- 0x562AC0) is GS +0x4E4, seconds left, counted down
// by 0x36A080, which ends the match at 0. GameInfo_TE_BP has m_maxMatchTime 20
// and m_maxRoundTime 11, so left alone the HUD counted the 20 minutes down
// across all rounds (seen 2026-12-23). So every round puts its own limit on the
// clock. GUESS: the original server did the same (its round code is not in the
// exe). Rounds 1-4 only (three, or four with one draw): a match with more
// drawn rounds ends on the clock, inside dn-dedicated's 45 min cap.
#define OFF_GS_TIME_LEFT 0x4E4
#define TE_CLOCKED_ROUNDS 4
static void TeSetRoundClock(uint8_t *gm, uint8_t *gs) {
  int32_t *left = (int32_t *)(gs + OFF_GS_TIME_LEFT);
  if (g_te.round > TE_CLOCKED_ROUNDS || *left <= 0)
    return;
  Logf("te: round %d -- match clock %d s -> %d s (the HUD's Round Time)", g_te.round, *left, TeRoundTimeSecs(gm));
  *left = TeRoundTimeSecs(gm);
}
// The clock must not reach 0 while the rounds run: not in a round's last
// seconds (its own timer above ends it) and not in the break after it. Called
// every second.
static void TeHoldMatchClock(uint8_t *gs) {
  int32_t *left = (int32_t *)(gs + OFF_GS_TIME_LEFT);
  if (g_te.phase != TE_WAIT && g_te.phase != TE_DONE && g_te.round <= TE_CLOCKED_ROUNDS && *left > 0 && *left < 2)
    *left = 2;
}

static void TeStartRound(uint8_t *gm, uint8_t *gs, DWORD now) {
  g_te.round++;
  TeOpenRound(gs, g_te.round);
  g_te.phase = TE_ROUND;
  g_te.phaseAt = now;
  g_te.seen[0] = g_te.seen[1] = false;
  g_te.peak[0] = g_te.peak[1] = 0;
  g_te.lastKiller = nullptr;
  memset(g_te.kills, 0, sizeof g_te.kills);
  TeSetRoundClock(gm, gs);
  gs[OFF_GS_TE_TRANSITION] = 0;
  TeResetRoundState(gs);
  TeForceNetUpdate(gs);
  // (roundNumber, serverLateJoinState) -- the parameter names the first live
  // match logged (2026-10-25). The client impl (PC vtable 0x2EF6670 +0xF58 =
  // 0x573970) skips its respawn step when the late-join state is 2; 0 here.
  TeSendAll(gs, L"ClientNewRoundStarts", g_te.round, 0);
  Logf("te: round %d started (score %d-%d, %d s limit, sides %s)", g_te.round, g_te.wins[0], g_te.wins[1],
       TeRoundTimeSecs(gm), TeSidesSwapped() ? "swapped" : "as placed");
  TeSendTeamInfo(gs, true);
}

// ---------------------------------------------------------------------------
// Team Elimination: sides, fighter spawns, the winners' ships, ready-up and the
// team HUD (2026-10-29).
//
// The rules (Grey Box, "Dreadnought Patch Notes v1.1.0", 2017): "Winning team
// of a round cannot change loadouts for next round", "Enemy ship classes are
// set to unknown until you see them or a teammate calls them out", "Fighter
// Jets respawn closer to the action", "Spawn locations are swapped between
// rounds", "Players can ready-up between rounds to spawn faster".
//
// Verified in the exe and maps 2026-10-29:
//   - YGameMode_TeamElimination has the switches for three of them,
//     m_swapTeamsOnNewRound and m_disableShipSelectionForWinningTeam (bools,
//     registered beside m_numberOfRoundsToWin), and nothing reads them. Its
//     ctor (0x362790) sets only five empty FStrings (+0xA70..+0xA90, the
//     "enemies remaining" voice templates -- empty, so there is nothing to
//     play) and GameInfo_TE_BP only m_maxRoundTime 11, m_maxMatchTime 20,
//     m_timeSinceDamageToShowLastTarget 30. So every TE setting reads 0 here.
//   - Sides: every TE map's persistent level has 8 + 8 team capital starts
//     tagged YGMF_TE (YPlayerStartTE_Team1/2) and 25..47 team-less YGMF_TE
//     starts with m_onlyFighterJets (+0x425; Spawn_JetFighter). The new-round
//     respawn the mod used, ReplaceShipWithActiveLoadoutForNewRound (0x590B80),
//     calls SpawnNearActor(pc, active loadout id (+0xB0), pc, 0) (0x599470):
//     near the controller's OWN position, wherever the player last was -- no
//     sides at all from round 2 on. The server build chose the actor.
//   - Fighter starts: the player-start chooser 0x36C1A0 skips every start with
//     +0x425 set, so nothing in the exe ever uses the jet starts; and it takes
//     the TDM / Conquest starts too (the mode check is the return-true stub).
//   - Ready-up: the client's key (OnToggleReadyUpRequest -> 0x58B1E0) during a
//     round transition (GS +0x1E90) marks itself ready in the HUD (0x5637D0,
//     always 1) and sends ServerPlayerReadyUpForMatch(false) (0x61E900; exec
//     thunk 0x772380). Its server body 0x592210 does nothing without wave
//     spawning, so the mod listens to the thunk. (Until 2026-12-22 the mod
//     hooked Havoc's ServerReadyUpPlayerForNextWave, which TE never sends:
//     0 ready-ups in 149 pre-rounds.)
//   - The team HUD: AYGameState_TE::ClientTeamEliminationPlayersChanged
//     (NetMulticast, thunk 0x7475A0 -> GS vtable +0x830 = 0x390A60) takes a
//     YTeamEliminationHUDTeamInfo of parallel arrays -- +0x08 m_playerID
//     (FString), +0x18 m_classID (int32), +0x28 m_eliminated (uint8), +0x38
//     m_spotted (uint8), +0x48 m_teamID (int32) -- and hands them to the HUD's
//     team list (0x55B720 -> 0x4990C0), then marks each eliminated id
//     (0x559010 -> 0x492270, ids compared case-insensitively; any unique string
//     works). Nothing sends it. Spotting itself is native and live: the client's
//     ServerSetPawnToSpotted (impl 0x592BB0) sets YPlayerReplicationInfo
//     m_isSpotted (+0x94A, 0x5C2960) or the NPC one (+0x669, 0x2E21F0).
//
// So, on TE hosts:
//   - new rounds put each human at a capital start of their side (the i-th
//     player of a team at its i-th start, by name), sides swapped every other
//     round; the old controller-position respawn is the fallback;
//   - the chooser admits only YGMF_ALL / YGMF_TE starts (sides swapped as
//     above), and for an eliminated player only the jet starts;
//   - a human on the round's winning team gets the same ship back for the next
//     round even if they picked another in the pre-round;
//   - when every human has readied up in the pre-round, the round starts;
//   - the team list goes to the clients whenever it changes: every player's
//     class, team, spotted flag and whether they lost their capital ship this
//     round; m_isSpotted is cleared for everyone at each round start.
// GUESSES: the sides alternate every round (the notes say only "swapped
// between rounds"); the chooser's own rating decides which jet start is
// "closer to the action"; the winner's ship is restored on the server rather
// than locked in the client's menu; clearing m_isSpotted per round; the HUD ids
// are the player states' addresses.
#define RVA_PC_SPAWN_NEAR_ACTOR 0x599470      // (pc, const loadout id*, AActor* near, bool)
#define RVA_PC_AFTER_NEW_ROUND_SPAWN 0x5953A0 // what 0x590B80 tail-calls after it
#define OFF_LOADOUT_ID 0xB0
#define OFF_PRI_SPOTTED 0x94A
#define OFF_PRI_SHIP_CLASS 0x941
typedef void(__fastcall *tSpawnNearActor)(void *pc, void *loadoutId, void *nearActor, uint8_t flag);
static bool TeIsEliminated(void *pc);

static bool TeSpawnsEnabled() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_TE_SPAWNS", "dn_host_no_te_spawns.txt") ? 0 : 1;
  return s_on == 1;
}
static bool TeWinnerLockOn() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_TE_WINNER_LOCK", "dn_host_no_te_winner_lock.txt") ? 0 : 1;
  return s_on == 1;
}
static bool TeHudOn() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_TE_HUD", "dn_host_no_te_hud.txt") ? 0 : 1;
  return s_on == 1;
}

static bool IsTeamEliminationMode(void *gm) {
  static void *s_gm = nullptr;
  static bool s_te = false;
  if (gm != s_gm) {
    s_gm = gm;
    s_te = gm && ClassChainContains((UObjectMin *)gm, "YGameMode_TeamElimination");
  }
  return s_te && TeSpawnsEnabled();
}

// The round whose sides apply now (in the pre-round, the next one).
static int TeSideRound() { return g_te.phase == TE_PRE ? g_te.round + 1 : (g_te.round > 0 ? g_te.round : 1); }
static bool TeSidesSwapped() { return g_te.gm && TeSideRound() % 2 == 0; }

static const char *PrepareTeStarts(void *ctrl, int *hidden, int *ours) {
  static uint8_t *s_all[1024];
  int n = AllPlayerStarts(s_all, 1024);
  *hidden = *ours = 0;
  bool jets = g_te.phase == TE_ROUND && TeIsEliminated(ctrl);
  bool swap = !jets && TeSidesSwapped();
  for (int i = 0; i < n; ++i) {
    uint8_t *ps = s_all[i];
    uint8_t mode = ps[OFF_PS_GAME_MODE], team = ps[OFF_PS_TEAM];
    bool jetStart = ps[OFF_PS_ONLY_JETS] != 0;
    if (jets) {
      if (mode == YGMF_TE && jetStart) {
        if (ps[OFF_PS_ACTIVE]) {
          PatchStart(ps, OFF_PS_ONLY_JETS, 0);
          ++*ours;
        }
      } else if (ps[OFF_PS_ACTIVE]) {
        PatchStart(ps, OFF_PS_ACTIVE, 0);
        ++*hidden;
      }
      continue;
    }
    if (mode != YGMF_ALL && mode != YGMF_TE) {
      if (ps[OFF_PS_ACTIVE]) {
        PatchStart(ps, OFF_PS_ACTIVE, 0);
        ++*hidden;
      }
      continue;
    }
    if (jetStart)
      continue; // the game skips these for every other spawn
    *ours += ps[OFF_PS_ACTIVE] ? 1 : 0;
    if (swap && mode == YGMF_TE && (team == 1 || team == 2))
      PatchStart(ps, OFF_PS_TEAM, (uint8_t)(3 - team));
  }
  return jets ? "TE jet" : swap ? "ALL/TE (sides swapped)" : "ALL/TE";
}

// The chooser (0x36C1A0) found no start under the TE rule. It drops every
// start its blocked test (YPlayerStart vtable +0x5F0 = 0x5BBAE0) fails: the
// start's m_inUseByPlayer (+0x440, cleared by its m_timerHandle_CoolDown
// +0x430) is set, or a ship stands within m_radiusOfBlockByPawn (+0x41C) --
// field names from the reflection registrar 0x7A87A0. Measured: from round 2
// of every sides-swapped TE match since 2026-10-29, every spawn (each refilled
// bot, and the human's own respawn ~1.6 s after the round started) found all
// of its side blocked and the unfiltered fallback dropped it on a random
// start anywhere on the map. Which half of the test blocks them is not known
// yet (logged here). So this picks among the TE starts the rule left for the
// spawning team -- the game mode's spawn team (+0x748) for a bot, else the
// controller's (+0xC30), as the chooser reads them -- the one farthest from
// every live ship, which is an unblocked one whenever one exists.
#define OFF_GM_SPAWN_TEAM 0x748
#define OFF_PS_IN_USE 0x440
#define OFF_PS_BLOCK_RADIUS 0x41C
#define YGMF_IGNORED_TEAM 4 // the chooser skips starts with m_team 4
// teOnly: Team Elimination's own starts. Otherwise what the game's chooser
// admits for a multiplayer mode (anything but a Conquest start).
static void *TePickStart(void *gm, void *ctrl, int *cands, int *inUse, int *nearShip, bool teOnly) {
  *cands = *inUse = *nearShip = 0;
  int team = (int)*(uint32_t *)((uint8_t *)gm + OFF_GM_SPAWN_TEAM);
  if (!team && ctrl && IsReadable((uint8_t *)ctrl + 0xC30, 1))
    team = ((uint8_t *)ctrl)[0xC30];
  static float s_ships[512][3];
  int ns = 0;
  uint8_t *base = (uint8_t *)g_base;
  if (IsReadable(base + RVA_SHIP_LIST, 16)) {
    void **arr = *(void ***)(base + RVA_SHIP_LIST);
    int n = *(int32_t *)(base + RVA_SHIP_LIST + 8);
    if (n > 0 && n <= 512 && IsReadable(arr, (size_t)n * 8))
      for (int i = 0; i < n; ++i) {
        uint8_t *p = (uint8_t *)arr[i];
        if (p && IsReadable(p + OFF_PAWN_STATE, 1) && p[OFF_PAWN_STATE] != 2 && p[OFF_PAWN_STATE] != 3 &&
            ActorLocation(p, s_ships[ns]))
          ++ns;
      }
  }
  static uint8_t *s_all[1024];
  int n = AllPlayerStarts(s_all, 1024);
  uint8_t *best = nullptr;
  float bestD = -1.f;
  // A bot picked a start for is not in the ship list until the scene manager
  // makes it, so a start stays taken for a while after it was handed out.
  static struct { void *ps; DWORD at; } s_recent[32];
  static int s_recentNext = 0;
  DWORD now = GetTickCount();
  for (int i = 0; i < n; ++i) {
    uint8_t *ps = s_all[i];
    int t = ps[OFF_PS_TEAM];
    // TE starts only: the rule's YGMF_ALL starts include the orbit starts
    // (Orbit_YPlayerStart_T1/T2, smoke 2026-11-02), which are not in the arena.
    uint8_t mode = ps[OFF_PS_GAME_MODE];
    if ((teOnly ? mode != YGMF_TE : mode == YGMF_TER) || !ps[OFF_PS_ACTIVE] || ps[OFF_PS_ONLY_JETS] || t == YGMF_IGNORED_TEAM ||
        (t && t != team))
      continue;
    float at[3];
    if (!ActorLocation(ps, at))
      continue;
    ++*cands;
    if (*(void **)(ps + OFF_PS_IN_USE))
      ++*inUse;
    float d = 3.4e38f;
    for (int k = 0; k < ns; ++k) {
      float dx = s_ships[k][0] - at[0], dy = s_ships[k][1] - at[1], dz = s_ships[k][2] - at[2];
      float d2 = dx * dx + dy * dy + dz * dz;
      if (d2 < d)
        d = d2;
    }
    float r = *(float *)(ps + OFF_PS_BLOCK_RADIUS);
    if (d < r * r)
      ++*nearShip;
    for (auto &e : s_recent)
      if (e.ps == ps && now - e.at < 8000)
        d = 0.f;
    if (d > bestD) {
      bestD = d;
      best = ps;
    }
  }
  if (best)
    s_recent[s_recentNext++ % 32] = {best, now};
  return best;
}

// One side's TE capital starts, by name.
static int TeSideStarts(int team, uint8_t **out, int cap) {
  static uint8_t *s_all[1024];
  int n = AllPlayerStarts(s_all, 1024), k = 0;
  for (int i = 0; i < n && k < cap; ++i) {
    uint8_t *ps = s_all[i];
    if (ps[OFF_PS_GAME_MODE] == YGMF_TE && ps[OFF_PS_TEAM] == team && !ps[OFF_PS_ONLY_JETS])
      out[k++] = ps;
  }
  for (int a = 1; a < k; ++a)
    for (int b = a; b > 0; --b) {
      const char *x = NameText(((UObjectMin *)out[b - 1])->Name), *y = NameText(((UObjectMin *)out[b])->Name);
      int nx = ((UObjectMin *)out[b - 1])->Name.Number, ny = ((UObjectMin *)out[b])->Name.Number;
      int c = x && y ? strcmp(x, y) : 0;
      if (c < 0 || (c == 0 && nx <= ny))
        break;
      uint8_t *t = out[b];
      out[b] = out[b - 1];
      out[b - 1] = t;
    }
  return k;
}

static int TePcTeam(uint8_t *pc) {
  uint8_t *pri = IsReadable(pc + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(pc + OFF_PC_PLAYER_STATE) : nullptr;
  int t = pri && IsReadable(pri + OFF_PRI_TEAM, 1) ? pri[OFF_PRI_TEAM] : 0;
  return t == 1 || t == 2 ? t : 0;
}

// The new-round spawn of 0x590B80, near the given start instead of the controller.
static bool TeSpawnAt(void *pc, uint8_t *start) {
  uint8_t *mgr = (uint8_t *)TeLoadoutManager(pc);
  uint8_t *lo = mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(uint8_t **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
  if (!lo || !start || !IsReadable(lo + OFF_LOADOUT_ID, 8))
    return false;
  ((tSpawnNearActor)(g_base + RVA_PC_SPAWN_NEAR_ACTOR))(pc, lo + OFF_LOADOUT_ID, start, 0);
  ((tPcVoid)(g_base + RVA_PC_AFTER_NEW_ROUND_SPAWN))(pc);
  return true;
}

// The round's winners keep their ship: remembered at the round's end.
static void TeRememberWinners(uint8_t *gs, int winner) {
  memset(g_te.keep, 0, sizeof g_te.keep);
  g_te.lastWinner = winner;
  if (!winner || !TeWinnerLockOn())
    return;
  uint8_t *pcs[16];
  int n = TeHumanPCs(gs, pcs, 16), k = 0;
  for (int i = 0; i < n && k < 16; ++i) {
    if (TePcTeam(pcs[i]) != winner)
      continue;
    void *lo = nullptr;
    for (auto &e : g_te.elim)
      if (e.pc == pcs[i])
        lo = e.capital;
    if (!lo) {
      uint8_t *mgr = (uint8_t *)TeLoadoutManager(pcs[i]);
      lo = mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
    }
    if (lo)
      g_te.keep[k++] = {pcs[i], lo};
  }
  Logf("te: round %d winners (team %d): %d human ship(s) kept for the next round", g_te.round, winner, k);
}
static void TeApplyKeep(void *pc) {
  for (auto &k : g_te.keep) {
    if (k.pc != pc || !k.loadout)
      continue;
    uint8_t *mgr = (uint8_t *)TeLoadoutManager(pc);
    void *now = mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
    if (mgr && now != k.loadout) {
      ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, k.loadout, 1);
      Logf("te: %p won the last round -- its pick %p undone, ship %p kept", pc, now, k.loadout);
    }
  }
}

// Ready-up between rounds.
static bool TeAllReady(uint8_t *gs) {
  uint8_t *pcs[16];
  int n = TeHumanPCs(gs, pcs, 16);
  if (n == 0)
    return false;
  for (int i = 0; i < n; ++i) {
    bool r = false;
    for (int j = 0; j < g_te.numReady; ++j)
      r |= g_te.ready[j] == pcs[i];
    if (!r)
      return false;
  }
  return true;
}
static void TeSetReady(void *pc, bool ready) {
  if (!g_te.gm)
    return;
  int at = -1;
  for (int j = 0; j < g_te.numReady; ++j)
    if (g_te.ready[j] == pc)
      at = j;
  if (ready == (at >= 0))
    return;
  if (ready && at < 0 && g_te.numReady < 16)
    g_te.ready[g_te.numReady++] = pc;
  if (!ready && at >= 0)
    g_te.ready[at] = g_te.ready[--g_te.numReady];
  uint8_t *gs = TeGameState((uint8_t *)g_te.gm);
  uint8_t *pcs[16];
  int n = gs ? TeHumanPCs(gs, pcs, 16) : 0;
  Logf("te: %p %s (phase %d, round %d; %d of %d humans ready)", pc, ready ? "READY for the next round" : "not ready",
       g_te.phase, g_te.round, g_te.numReady, n);
}
#define RVA_EXEC_SERVER_READY_FOR_MATCH 0x772380 // execServerPlayerReadyUpForMatch
static tExecThunk g_origExecReadyForMatch = nullptr;
static void __fastcall HookExecReadyForMatch(void *pc, uint8_t *stack, void *result) {
  g_origExecReadyForMatch(pc, stack, result);
  __try {
    // The parameter is always false here and the client only ever shows
    // "ready" (see above), so every call means ready.
    if (g_te.phase == TE_POST || g_te.phase == TE_PRE)
      TeSetReady(pc, true);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// The team HUD.
struct TeTeamInfoArgs {
  FStringMin ids[32];
  wchar_t idbuf[32][24];
  int32_t cls[32], team[32];
  uint8_t elim[32], spotted[32];
  int n;
};
static UObjectMin *g_teTeamInfoProp = nullptr;
static void TeTeamInfoLayout(int off[5]) {
  static int s_off[5] = {0x08, 0x18, 0x28, 0x38, 0x48}, s_done = 0;
  static const char *kNames[5] = {"m_playerID", "m_classID", "m_eliminated", "m_spotted", "m_teamID"};
  if (!s_done && g_teTeamInfoProp) {
    s_done = 1;
    for (int k = 0x70; k <= 0x80; k += 8) {
      UObjectMin *st = IsReadable((uint8_t *)g_teTeamInfoProp + k, 8) ? *(UObjectMin **)((uint8_t *)g_teTeamInfoProp + k) : nullptr;
      if (!st || !IsReadable(st, 0x40) || strcmp(ClassNameOf(st), "ScriptStruct"))
        continue;
      for (UObjectMin *f = *(UObjectMin **)((uint8_t *)st + 0x38); f && IsReadable(f, 0x58);
           f = *(UObjectMin **)((uint8_t *)f + 0x28)) {
        const char *nm = NameText(f->Name);
        for (int j = 0; j < 5; ++j)
          if (nm && !strcmp(nm, kNames[j]))
            s_off[j] = (int)*(uint32_t *)((uint8_t *)f + 0x50);
      }
      Logf("te: YTeamEliminationHUDTeamInfo (struct at UStructProperty +0x%X): m_playerID +0x%X, m_classID +0x%X, "
           "m_eliminated +0x%X, m_spotted +0x%X, m_teamID +0x%X", k, s_off[0], s_off[1], s_off[2], s_off[3], s_off[4]);
      break;
    }
  }
  for (int j = 0; j < 5; ++j)
    off[j] = s_off[j];
}
static void FillTeTeamInfo(uint8_t *parms, const char *pc, const char *pn, uint32_t off, void *ctx) {
  TeTeamInfoArgs *a = (TeTeamInfoArgs *)ctx;
  if (strcmp(pc, "StructProperty") || off + 0x58 > 256)
    return;
  int o[5];
  TeTeamInfoLayout(o);
  uint8_t *s = parms + off;
  void *arrays[5] = {a->ids, a->cls, a->elim, a->spotted, a->team};
  for (int j = 0; j < 5; ++j) {
    *(void **)(s + o[j]) = a->n ? arrays[j] : nullptr;
    *(int32_t *)(s + o[j] + 8) = a->n;
    *(int32_t *)(s + o[j] + 12) = a->n;
  }
}
// One bot slot of the game mode (list entry i, see the bot census): its info
// actor (YNPCReplicationInfo, gm+0x9A0), team, and its ship if it has one now
// (scene manager entry gm+0x990[i]).
#define OFF_GM_NPC_SCENE_IDS 0x990
#define OFF_NPC_PRI_RESPAWN 0x54C // seconds until this bot may respawn
#define OFF_NPC_PRI_SPOTTED 0x669 // YNPCReplicationInfo m_isSpotted (setter 0x2E21F0)
#define TE_MAX_SLOTS 512
struct TeBot {
  uint8_t *pri, *pawn, *entry;
  int team;
};
static int TeBotSlots(uint8_t *gm) {
  if (!IsReadable(gm + OFF_GM_NPC_LIST, OFF_GM_NPC_SLOTS + 12 - OFF_GM_NPC_LIST))
    return 0;
  int n = *(int32_t *)(gm + OFF_GM_NPC_COUNT), slots = *(int32_t *)(gm + OFF_GM_NPC_SLOTS + 8);
  if (slots < n)
    n = slots;
  if (n <= 0 || n > TE_MAX_SLOTS || !IsReadable(*(void **)(gm + OFF_GM_NPC_LIST), (size_t)n * NPC_ENTRY_SIZE) ||
      !IsReadable(*(void **)(gm + OFF_GM_NPC_SLOTS), (size_t)n * 8))
    return 0;
  return n;
}
static bool TeBotAt(uint8_t *gm, int i, TeBot *b) {
  memset(b, 0, sizeof *b);
  tWeakGet weak = (tWeakGet)(g_base + RVA_WEAK_PTR_GET);
  b->entry = *(uint8_t **)(gm + OFF_GM_NPC_LIST) + (size_t)i * NPC_ENTRY_SIZE;
  b->team = b->entry[8];
  b->pri = (uint8_t *)weak(*(uint8_t **)(gm + OFF_GM_NPC_SLOTS) + (size_t)i * 8);
  if (!b->pri || (b->team != 1 && b->team != 2))
    return false;
  uint8_t *ids = *(uint8_t **)(gm + OFF_GM_NPC_SCENE_IDS);
  uint8_t *sm = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  if (i < *(int32_t *)(gm + OFF_GM_NPC_SCENE_IDS + 8) && IsReadable(ids + (size_t)i * 4, 4) && sm &&
      IsReadable(sm + OFF_SCENE_NPCS, 16)) {
    int id = *(int32_t *)(ids + (size_t)i * 4);
    uint8_t *data = *(uint8_t **)(sm + OFF_SCENE_NPCS);
    if (id >= 0 && id < *(int32_t *)(sm + OFF_SCENE_NPCS_COUNT) &&
        IsReadable(data + (size_t)id * NPC_SPAWN_SIZE, NPC_SPAWN_SIZE))
      b->pawn = (uint8_t *)weak(data + (size_t)id * NPC_SPAWN_SIZE + OFF_SCENE_NPC_PAWN);
  }
  return true;
}
// The class of a live capital ship, else 0.
static int TeLiveClass(uint8_t *pawn) {
  int cls = pawn && IsReadable(pawn + OFF_PAWN_STATE, 1) ? pawn[OFF_PAWN_SHIP_CLASS] : 0;
  return cls >= 1 && cls <= 15 && pawn[OFF_PAWN_STATE] != 2 && pawn[OFF_PAWN_STATE] != 3 ? cls : 0;
}

static TeHudRow *TeHudRowFor(void *pri) {
  TeHudRow *free = nullptr;
  for (auto &r : g_te.hud) {
    if (r.pri == pri)
      return &r;
    if (!r.pri && !free)
      free = &r;
  }
  if (free)
    *free = {pri, 0, false};
  return free;
}
// Losses stay on the icons after the round ends: the result banner draws them
// (0x49D0D0, a skull per eliminated ship) from the same list.
static bool TeShowsLosses() { return g_te.phase == TE_ROUND || g_te.phase == TE_POST; }
static void TeSendTeamInfo(uint8_t *gs, bool force) {
  if (!TeHudOn() || !IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return;
  static TeTeamInfoArgs a;
  memset(&a, 0, sizeof a);
  int elimN = 0, spottedN = 0;
  for (int i = 0; i < count && a.n < 32; ++i) {
    uint8_t *pri = arr[i];
    if (!IsReadable(pri, OFF_PRI_SPOTTED + 1) || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo"))
      continue;
    int team = pri[OFF_PRI_TEAM];
    if (team != 1 && team != 2)
      continue;
    uint8_t *ctrl = IsReadable(pri + OFF_ACTOR_OWNER, 8) ? *(uint8_t **)(pri + OFF_ACTOR_OWNER) : nullptr;
    uint8_t *pawn = ctrl && IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr;
    int pcls = pawn && IsReadable(pawn + OFF_PAWN_STATE, 1) ? pawn[OFF_PAWN_SHIP_CLASS] : 0;
    bool live = pcls >= 1 && pcls <= 15 && pawn[OFF_PAWN_STATE] != 2 && pawn[OFF_PAWN_STATE] != 3;
    TeHudRow *row = TeHudRowFor(pri);
    if (row && live) {
      row->had = true;
      row->cls = pcls;
    }
    int k = a.n++;
    swprintf(a.idbuf[k], 24, L"%llX", (unsigned long long)(uintptr_t)pri);
    a.ids[k] = {a.idbuf[k], (int32_t)wcslen(a.idbuf[k]) + 1, 24};
    a.cls[k] = row && row->cls ? row->cls : pri[OFF_PRI_SHIP_CLASS];
    a.team[k] = team;
    a.elim[k] = TeShowsLosses() && row && row->had && !live ? 1 : 0;
    a.spotted[k] = pri[OFF_PRI_SPOTTED] ? 1 : 0;
    elimN += a.elim[k];
    spottedN += a.spotted[k];
  }
  // The bots. Until 2026-12-22 only players were listed, so with bots in both
  // teams the panel showed one or two ships out of sixteen.
  int players = a.n;
  uint8_t *gm = (uint8_t *)g_te.gm;
  for (int i = 0, n = gm ? TeBotSlots(gm) : 0; i < n && a.n < 32; ++i) {
    TeBot b;
    if (!TeBotAt(gm, i, &b) || !IsReadable(b.pri, OFF_NPC_PRI_SPOTTED + 1))
      continue;
    int live = TeLiveClass(b.pawn);
    TeHudRow *row = TeHudRowFor(b.pri);
    if (row && live) {
      row->had = true;
      row->cls = live;
    }
    int k = a.n++;
    swprintf(a.idbuf[k], 24, L"%llX", (unsigned long long)(uintptr_t)b.pri);
    a.ids[k] = {a.idbuf[k], (int32_t)wcslen(a.idbuf[k]) + 1, 24};
    a.cls[k] = row ? row->cls : live;
    a.team[k] = b.team;
    a.elim[k] = TeShowsLosses() && row && row->had && !live ? 1 : 0;
    a.spotted[k] = b.pri[OFF_NPC_PRI_SPOTTED] ? 1 : 0;
    elimN += a.elim[k];
    spottedN += a.spotted[k];
  }
  static uint32_t s_lastSig = 0xFFFFFFFF;
  uint32_t sig = (uint32_t)a.n * 2654435761u;
  for (int i = 0; i < a.n; ++i) {
    sig = (sig ^ (uint32_t)(a.cls[i] << 4 | a.team[i] << 2 | a.elim[i] << 1 | a.spotted[i])) * 16777619u;
    for (const wchar_t *c = a.idbuf[i]; *c; ++c)
      sig = (sig ^ (uint32_t)*c) * 16777619u;
  }
  if (!force && sig == s_lastSig)
    return;
  s_lastSig = sig;
  if (!g_teTeamInfoProp) {
    FNameMin nm = {};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&nm, L"ClientTeamEliminationPlayersChanged", 1);
    void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(gs, *(uint64_t *)&nm);
    g_teTeamInfoProp = fn && IsReadable((uint8_t *)fn + 0x40, 8) ? *(UObjectMin **)((uint8_t *)fn + 0x38) : nullptr;
  }
  bool sent = CallNamed(gs, L"ClientTeamEliminationPlayersChanged", FillTeTeamInfo, &a);
  Logf("te: team HUD -> %d player(s) and %d bot(s), %d eliminated, %d spotted%s", players, a.n - players, elimN,
       spottedN,
       sent ? "" : " -- ClientTeamEliminationPlayersChanged NOT FOUND");
}

// Round start: nobody has lost a ship yet, nobody is spotted. GUESS: the reset.
static void TeResetRoundState(uint8_t *gs) {
  for (auto &r : g_te.hud)
    r.had = false;
  g_te.numReady = 0;
  uint8_t *gm = (uint8_t *)g_te.gm;
  for (int i = 0, n = gm ? TeBotSlots(gm) : 0; i < n; ++i) {
    TeBot b;
    if (TeBotAt(gm, i, &b) && IsReadable(b.pri, OFF_NPC_PRI_SPOTTED + 1) && b.pri[OFF_NPC_PRI_SPOTTED]) {
      b.pri[OFF_NPC_PRI_SPOTTED] = 0;
      TeForceNetUpdate(b.pri);
    }
  }
  if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return;
  for (int i = 0; i < count; ++i)
    if (IsReadable(arr[i], OFF_PRI_SPOTTED + 1) && ClassChainContains((UObjectMin *)arr[i], "YPlayerReplicationInfo") &&
        arr[i][OFF_PRI_SPOTTED]) {
      arr[i][OFF_PRI_SPOTTED] = 0;
      TeForceNetUpdate(arr[i]);
    }
}

// The round's result banner. ClientPostRoundEnd (0x573B40) shows victory or
// defeat only when the LAST m_rounds entry's winner (+4) is 1 or 2 -- anything
// else is "Draw" -- and it reads the client's replicated copy. Sent in the same
// tick as the winner was written, the RPC beat the game state's next update:
// the first live round won 7-0 showed "Draw" (2026-11-02). So the winner is
// written and the game state flushed at the round's end, and the RPC (and, for
// the deciding round, the match end) follows a tick later. GUESS: one second
// is enough for the property to arrive first.
static void TeSendPostRoundEnd(uint8_t *gm, uint8_t *gs) {
  g_te.postPending = false;
  uint8_t *last = TeLastRound(gs);
  Logf("te: round %d result sent (m_rounds last entry: round %d, winner %d)", g_te.round, last ? *(int32_t *)last : -1,
       last ? last[4] : -1);
  TeSendAll(gs, L"ClientPostRoundEnd", TeSeconds(gm, OFF_GM_TE_POST_ROUND, 8), 0);
  if (g_te.endPending) {
    g_te.endPending = false;
    Logf("te: ending the match");
    void **vt = *(void ***)gm;
    ((void(__fastcall *)(void *))vt[VT_GM_END_MATCH / 8])(gm);
  }
}

// ---------------------------------------------------------------------------
// Round reset: every round starts with two full teams of new ships
// (2026-12-22). Until then the ships that survived a round stayed where they
// were, damaged, and the destroyed bots came back only after the next round
// had started: in 141 of 152 round starts no bot was back yet, so a player of
// the losing team began alone against 2-8 ships.
//
// GUESS: that the original gave everyone a new ship. It fits its rules ("Spawn
// locations are swapped between rounds", "Players can ready-up between rounds
// to spawn faster", "The team that won the previous round keeps the same
// ships"), but no source says it outright.
//
// The game's own parts (verified in the exe):
//   - AActor::Destroy 0x1716740(actor, 0, 1): how AYPlayerController::
//     SpawnPlayer (0x5998A0) itself removes the live ship a player swaps out:
//     no kill, no score, and AYPawn's Destroyed (0x575970) takes it off the
//     ship list at once. So a player's surviving ship needs nothing here.
//   - A bot slot is free when its scene entry's ship is gone (0x259650) and its
//     info actor's respawn time (+0x54C) is 0. That time runs down only while
//     m_enableSpawnAI is set, which is what made the bots late. 0x371350
//     (gm, 0) names the next free slot; 0x3822F0 (gm, 0, keep) spawns it, with
//     the ship the slot had before when keep is set (list entry +0x30) and a
//     random one of its list otherwise.
//   - AYNPCAIController +0xAFA halts a bot; NpcAiStartTick clears it.
#define RVA_ACTOR_DESTROY 0x1716740
#define RVA_GM_NEXT_FREE_NPC 0x371350
#define RVA_GM_SPAWN_NPC 0x3822F0
#define OFF_NPC_ENTRY_SHIP 0x30
#define TE_SPAWNS_PER_TICK 4
#define TE_REFILL_GRACE_MS 12000 // GUESS: how long a round start waits for missing bots
typedef uint8_t(__fastcall *tActorDestroy)(void *actor, uint8_t netForce, uint8_t modifyLevel);
typedef int(__fastcall *tGmNextFreeNpc)(void *gm, uint8_t any);
typedef void *(__fastcall *tGmSpawnNpc)(void *gm, uint8_t any, uint8_t keepShip);

static bool TeHoldBots() { return g_te.gm && g_te.phase == TE_PRE; }

// Takes the bots' ships (and wrecks) of the last round off the map.
static int TeRemoveBots(uint8_t *gm, int onlyTeam) {
  int removed = 0;
  for (int i = 0, n = TeBotSlots(gm); i < n; ++i) {
    TeBot b;
    if (!TeBotAt(gm, i, &b) || !b.pawn || (onlyTeam && b.team != onlyTeam))
      continue;
    ((tActorDestroy)(g_base + RVA_ACTOR_DESTROY))(b.pawn, 0, 1);
    ++removed;
  }
  return removed;
}

// Bots each side should have and has.
static void TeCountBots(uint8_t *gm, int want[2], int have[2]) {
  want[0] = want[1] = have[0] = have[1] = 0;
  for (int i = 0, n = TeBotSlots(gm); i < n; ++i) {
    TeBot b;
    if (!TeBotAt(gm, i, &b))
      continue;
    ++want[b.team - 1];
    have[b.team - 1] += TeLiveClass(b.pawn) ? 1 : 0;
  }
}

// One pre-round tick: spawns missing bots and holds the ones that are there.
static void TeRefillTick(uint8_t *gm) {
  gm[OFF_GM_ENABLE_SPAWN_AI] = 0; // the mod spawns them; the game's own tick would pick the winners new ships
  int n = TeBotSlots(gm);
  for (int i = 0; i < n; ++i) {
    TeBot b;
    if (TeBotAt(gm, i, &b))
      *(float *)(b.pri + OFF_NPC_PRI_RESPAWN) = 0.f;
  }
  for (int k = 0; k < TE_SPAWNS_PER_TICK; ++k) {
    int slot = ((tGmNextFreeNpc)(g_base + RVA_GM_NEXT_FREE_NPC))(gm, 0);
    TeBot b;
    if (slot < 0 || slot >= n || !TeBotAt(gm, slot, &b))
      break;
    bool keep = TeWinnerLockOn() && g_te.lastWinner == b.team && *(int32_t *)(b.entry + OFF_NPC_ENTRY_SHIP) >= 0;
    ((tGmSpawnNpc)(g_base + RVA_GM_SPAWN_NPC))(gm, 0, keep ? 1 : 0);
    g_te.refilled++;
    g_te.keptShips += keep ? 1 : 0;
  }
  void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
  for (int i = 0; i < n; ++i) {
    TeBot b;
    if (!TeBotAt(gm, i, &b) || !TeLiveClass(b.pawn))
      continue;
    uint8_t *ctrl = *(uint8_t **)(b.pawn + OFF_PAWN_CONTROLLER);
    if (ctrl && IsReadable(ctrl + OFF_NPC_AI_HALTED, 1) && ClassIsAncestor(((UObjectMin *)ctrl)->Class, npcCls))
      ctrl[OFF_NPC_AI_HALTED] = 1;
  }
}

// Onslaught smoke mode only: every 4 s a command ship destroys an AI ship of
// the other team (fighter, assault ship, command ship in turn) -- the route of
// a real kill (TakeDamage -> Killed -> the Invasion scoring handlers), which a
// host without players never reaches in the few minutes of a test. The damage
// event is built as the creep controller's self-destruct builds it (0x2A1AFC).
// The killer has no player state, so no award is made: that part needs a match.
static void OnslaughtSmokeKills(uint8_t *gm) {
  static int s_tick = 0, s_kill = 0;
  if (s_tick++ % 4)
    return;
  int side = s_kill & 1, size = (s_kill / 2) % 3, foe = 1 - side;
  void **list = size == 0 ? g_onsSmallShip : size == 1 ? g_onsMidShip : g_onsBigShip;
  uint8_t *ship = (uint8_t *)list[foe], *killer = (uint8_t *)g_onsBigShip[side];
  uint8_t *ctrl = killer && IsReadable(killer + OFF_PAWN_CONTROLLER, 8) ? *(uint8_t **)(killer + OFF_PAWN_CONTROLLER) : nullptr;
  Logf("onslaught: SMOKE -- kill %d: team %d, killer %p, target size %d %p", s_kill, side + 1, ctrl, size, ship);
  ++s_kill;
  if (!ctrl || !ship || !IsReadable(ship + OFF_PAWN_STATE, 1) || ship[OFF_PAWN_STATE] >= 2)
    return;
  alignas(16) uint8_t evt[0x100] = {};
  *(uintptr_t *)evt = g_base + 0x2DF5510;
  *(void **)(evt + 8) = ((tStaticClassFn)(g_base + 0x1D17240))(L"/Script/Engine"); // UDamageType
  *(float *)(evt + 0x3C) = 1.0f;
  *(int32_t *)(evt + 0x94) = *(int32_t *)(evt + 0x9C) = *(int32_t *)(evt + 0xA4) = -1;
  float dmg = ((tPawnGetHealth)(g_base + RVA_PAWN_GET_HEALTH))(ship) * 20.0f;
  ((float(__fastcall *)(void *, float, void *, void *, void *))(*(void ***)ship)[0x520 / 8])(ship, dmg, evt, ctrl, killer);
}

// Smoke only (dn_host_te_smoke.txt): plays rounds with nobody joined. 20 s into
// each round one side's bots are taken off the map, team 2's in odd rounds and
// team 1's in even ones, so the match goes 1-0, 1-1, 2-1.
static void TeSmokeRound(uint8_t *gm, DWORD now) {
  static void *s_gm = nullptr;
  static int s_round = 0;
  if ((s_gm == gm && s_round == g_te.round) || now - g_te.phaseAt < 20000 ||
      !SwitchOn("DN_HOST_TE_SMOKE", "dn_host_te_smoke.txt"))
    return;
  s_gm = gm;
  s_round = g_te.round;
  int team = g_te.round % 2 ? 2 : 1;
  Logf("te: SMOKE -- round %d: %d ship(s) of team %d taken off the map", g_te.round, TeRemoveBots(gm, team), team);
}

// The mode's own ribbons, from the scoring table's texts:
//   Finisher 49  "Kill the last remaining enemy in Team Elimination."
//   Bold 48      "Kill 2 enemies while being the last player alive of your team"
//   Ace 50       "Kill the whole enemy team in Team Elimination all by yourself."
// The client's scorers for the first two are not in this build and Ace's reads
// kill records nothing writes, so none was ever awarded (0 in 108 results).
// Capital ships only, once per round each; a kill made in a fighter counts
// for Finisher and Ace (GUESS), not for Bold, whose player must be alive.
#define SCORING_EVENT_FEARLESS 48
#define SCORING_EVENT_FINISHER 49
#define SCORING_EVENT_PREDATOR 50
static void TeOnKill(void *gameMode, void *killer, void *victimPawn, int victimClass, int victimTeam) {
  if (g_te.gm != gameMode || g_te.phase != TE_ROUND || victimClass < 1 || victimClass > 15 || !victimTeam)
    return;
  g_te.lastKiller = nullptr;
  uint8_t *kc = (uint8_t *)killer;
  uint8_t *pri = kc && IsReadable(kc + OFF_PC_PLAYER_STATE, 8) ? *(uint8_t **)(kc + OFF_PC_PLAYER_STATE) : nullptr;
  if (!pri || !IsReadable(pri, OFF_PRI_TEAM + 1) || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo"))
    return;
  int team = pri[OFF_PRI_TEAM];
  if ((team != 1 && team != 2) || team == victimTeam)
    return;
  g_te.lastKiller = killer;
  TeKills *k = nullptr;
  for (auto &e : g_te.kills)
    if (e.pri == pri || (!k && !e.pri))
      k = &e;
  if (!k)
    return;
  k->pri = pri;
  k->kills++;
  int alive[2];
  TeCountShips(alive, victimPawn);
  uint8_t *own = IsReadable(kc + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(kc + OFF_CONTROLLER_PAWN) : nullptr;
  if (alive[team - 1] == 1 && TeLiveClass(own) && ++k->lastStand == 2) {
    AddScoringEvent(pri, SCORING_EVENT_FEARLESS);
    Logf("te: round %d ribbon -- Bold (2 kills as the last ship of team %d) -> %p", g_te.round, team, pri);
  }
  if (alive[victimTeam - 1] == 0) {
    AddScoringEvent(pri, SCORING_EVENT_FINISHER);
    Logf("te: round %d ribbon -- Finisher -> %p (%d kills this round)", g_te.round, pri, k->kills);
    if (g_te.peak[victimTeam - 1] > 0 && k->kills >= g_te.peak[victimTeam - 1]) {
      AddScoringEvent(pri, SCORING_EVENT_PREDATOR);
      Logf("te: round %d ribbon -- Ace (all %d ships of team %d) -> %p", g_te.round, k->kills, victimTeam, pri);
    }
  }
}

// The round score on the players' screens stayed 0 : 0 (operator, 2026-12-23,
// at 1-0). Verified in the exe and in UI_HUD's scripts: when m_rounds arrives
// (OnRep_Round -> 0x3A36F0) the client counts each side's won rounds itself
// and hands them to the HUD (0x59EFD0 -> 0x55B930 -> 0x4CF810 "m_teamState"),
// but the two numbers the HUD shows, 0x396A70 / 0x396B00, are 0 while the
// other side's m_numPlayersT2/T1 (GameState +0x4FC/+0x4F8) is 0. Those are not
// replicated; the client counts them in 0x384F80, which gives up at the first
// player state without a team -- and this listen host's own local player has
// none (scoreboard census "local players 1/0/0/0"). A dedicated server had no
// such player. So its player state is not sent to the clients: RemoteRole
// ROLE_None, set on the first tick, before anyone can join.
static void TeHideHostPlayer(uint8_t *gs) {
  static void *s_doneFor = nullptr;
  if (s_doneFor == gs || !IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
    return;
  for (int i = 0; i < count; ++i) {
    uint8_t *p = arr[i];
    if (!IsReadable(p, OFF_PRI_TEAM + 1) || !IsReadable(p + OFF_ACTOR_OWNER, 8) || p[OFF_PRI_TEAM] != 0)
      continue;
    uint8_t *c = *(uint8_t **)(p + OFF_ACTOR_OWNER);
    if (!IsReadable(c, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)c, "PlayerController") ||
        *(void **)(c + OFF_PC_NETCONNECTION))
      continue; // only the controller without a connection: the host's own
    int off = PropOffset((UObjectMin *)p, "RemoteRole");
    s_doneFor = gs;
    if (off <= 0 || off > 0x400 || p[off] > 3) {
      Logf("te: host's own player state %p -- RemoteRole not found (offset %d); the round score stays 0 : 0", p, off);
      return;
    }
    Logf("te: host's own player state %p (no team, %d player states so far) no longer sent to clients: RemoteRole "
         "(+0x%X) %d -> 0, so they can count the teams and show the round score", p, count, off, p[off]);
    p[off] = 0;
    return;
  }
}

// Every second, from the game-mode timer.
static void TeRoundsTick(uint8_t *gm) {
  __try {
    uint8_t *gs = TeGameState(gm);
    if (!gs)
      return;
    TeHideHostPlayer(gs);
    // Crash guard, on every TE host: never an empty m_rounds.
    if (!TeLastRound(gs))
      TeOpenRound(gs, g_te.gm == gm && g_te.round > 0 ? g_te.round : 1);
    DWORD now = GetTickCount();
    if (g_te.gm != gm) {
      memset(&g_te, 0, sizeof g_te);
      g_te.gm = gm;
      int r = IsReadable(gm + OFF_GM_TE_ROUNDS_TO_WIN, 4) ? *(int32_t *)(gm + OFF_GM_TE_ROUNDS_TO_WIN) : 0;
      g_te.rule = r >= 1 && r <= 5 ? r : TE_ROUNDS_TO_WIN_TEXT;
      Logf("te: match %p -- rounds armed: %d to win (game mode says %d), round limit %d s, post-round %d s, "
           "pre-round %d s, kill limit %d lifted", gm, g_te.rule, r, TeRoundTimeSecs(gm),
           TeSeconds(gm, OFF_GM_TE_POST_ROUND, 8), TeSeconds(gm, OFF_GM_TE_PRE_ROUND, 10),
           *(int32_t *)(gm + OFF_GM_KILLS_FOR_WINNING));
      *(int32_t *)(gm + OFF_GM_KILLS_FOR_WINNING) = ONS_KILL_LIMIT_OFF;
    }
    TeHoldMatchClock(gs);
    int alive[2];
    TeCountShips(alive);
    if (gs[OFF_GS_MATCH_RUNNING] && g_te.phase != TE_DONE)
      TeSendTeamInfo(gs, false);
    if (g_te.postPending && now - g_te.phaseAt >= 1000)
      TeSendPostRoundEnd(gm, gs);
    if (gs[OFF_GS_MATCH_OVER] && g_te.phase != TE_DONE) {
      Logf("te: the match ended during round %d (phase %d, score %d-%d) -- no more rounds", g_te.round, g_te.phase,
           g_te.wins[0], g_te.wins[1]);
      g_te.phase = TE_DONE;
      gm[OFF_GM_ENABLE_SPAWN_AI] = 0;
    }
    switch (g_te.phase) {
    case TE_WAIT: {
      // Smoke only (dn_host_te_smoke.txt): start the match 20 s in with nobody
      // joined, then report the side starts and send the team HUD once.
      static void *s_smoke = nullptr;
      static DWORD s_armedAt = 0;
      if (s_smoke != gm && SwitchOn("DN_HOST_TE_SMOKE", "dn_host_te_smoke.txt")) {
        if (!s_armedAt)
          s_armedAt = now;
        if (!gs[OFF_GS_MATCH_RUNNING] && now - s_armedAt > 20000) {
          Logf("te: SMOKE -- starting match %p with nobody joined", gm);
          ((void(__fastcall *)(void *))(*(void ***)gm)[0x660 / 8])(gm);
          ((void(__fastcall *)(void *, char))(g_base + 0x380F70))(gs, 1);
        } else if (gs[OFF_GS_MATCH_RUNNING]) {
          s_smoke = gm;
          uint8_t *side[16];
          for (int t = 1; t <= 2; ++t) {
            int k = TeSideStarts(t, side, 16);
            Logf("te: SMOKE -- team %d side: %d TE start(s), first %s", t, k,
                 k ? NameText(((UObjectMin *)side[0])->Name) : "none");
          }
          int h = 0, o = 0;
          const char *rule = PrepareTeStarts(nullptr, &h, &o);
          int patched = g_numStartPatches;
          {
            static uint8_t *s_dump[1024];
            int nd = AllPlayerStarts(s_dump, 1024);
            for (int i = 0; i < nd; ++i) {
              uint8_t *ps = s_dump[i];
              if ((ps[OFF_PS_GAME_MODE] != YGMF_ALL && ps[OFF_PS_GAME_MODE] != YGMF_TE) || ps[OFF_PS_ONLY_JETS])
                continue;
              float at[3] = {0, 0, 0};
              ActorLocation(ps, at);
              Logf("te: SMOKE -- start %s_%d mode %d team %d active %d jets %d in use %p radius %.0f at %.0f %.0f %.0f",
                   NameText(((UObjectMin *)ps)->Name), ((UObjectMin *)ps)->Name.Number, ps[OFF_PS_GAME_MODE],
                   ps[OFF_PS_TEAM], ps[OFF_PS_ACTIVE], ps[OFF_PS_ONLY_JETS], *(void **)(ps + OFF_PS_IN_USE),
                   *(float *)(ps + OFF_PS_BLOCK_RADIUS), at[0], at[1], at[2]);
            }
          }
          // A smoke match never leaves orbit, so ActivateBattlePlayerStarts has
          // not switched the battle starts on and the orbit ones off (live
          // matches have them so). Done here for good, not as a patch.
          RestoreStarts();
          {
            static uint8_t *s_on[1024];
            int no = AllPlayerStarts(s_on, 1024);
            for (int i = 0; i < no; ++i)
              s_on[i][OFF_PS_ACTIVE] = s_on[i][OFF_PS_GAME_MODE] == YGMF_TE ? 1 : 0;
          }
          uint32_t spawnTeam = *(uint32_t *)(gm + OFF_GM_SPAWN_TEAM);
          for (int t = 1; t <= 2; ++t) {
            *(uint32_t *)(gm + OFF_GM_SPAWN_TEAM) = (uint32_t)t;
            int c = 0, u = 0, s = 0;
            uint8_t *ps = (uint8_t *)TePickStart(gm, nullptr, &c, &u, &s, true);
            Logf("te: SMOKE -- own pick for team %d: %s (%d candidates, %d in use, %d ship-blocked; radius %.0f)", t,
                 ps ? NameText(((UObjectMin *)ps)->Name) : "none", c, u, s,
                 ps ? *(float *)(ps + OFF_PS_BLOCK_RADIUS) : -1.f);
          }
          *(uint32_t *)(gm + OFF_GM_SPAWN_TEAM) = spawnTeam;
          RestoreStarts();
          Logf("te: SMOKE -- chooser rule %s: %d hidden, %d usable, %d patches restored", rule, h, o, patched);
          ((void(__fastcall *)(void *, int))(*(void ***)gm)[0x9D0 / 8])(gm, 1); // the pre-match bot fill (0x3678F0)
          TeSendTeamInfo(gs, true);
        }
      }
      // The game's own bot tick does nothing in a match without players
      // (vtable +0x9A8), so the smoke match is filled by the refill.
      if (s_smoke == gm) {
        TeRefillTick(gm);
        int want[2], have[2];
        TeCountBots(gm, want, have);
        if (have[0] < want[0] || have[1] < want[1])
          break;
      }
      if (gs[OFF_GS_MATCH_RUNNING] && alive[0] > 0 && alive[1] > 0)
        TeStartRound(gm, gs, now);
      break;
    }
    case TE_ROUND: {
      for (int t = 0; t < 2; ++t) {
        g_te.seen[t] |= alive[t] > 0;
        if (alive[t] > g_te.peak[t])
          g_te.peak[t] = alive[t];
      }
      TeSmokeRound(gm, now);
      int winner = -1;
      const char *why = nullptr;
      bool settled = now - g_te.phaseAt > 15000 && g_te.seen[0] && g_te.seen[1];
      if (settled && (alive[0] == 0 || alive[1] == 0)) {
        winner = alive[0] ? 1 : alive[1] ? 2 : 0;
        why = "eliminated";
      } else if (now - g_te.phaseAt > (DWORD)TeRoundTimeSecs(gm) * 1000) {
        winner = alive[0] > alive[1] ? 1 : alive[1] > alive[0] ? 2 : 0; // GUESS
        why = "time";
      }
      if (winner < 0)
        break;
      TeRecordRound(gs, g_te.round, winner);
      if (winner)
        g_te.wins[winner - 1]++;
      TeRememberWinners(gs, winner);
      gs[OFF_GS_TE_TRANSITION] = 1;
      TeForceNetUpdate(gs);
      g_te.phase = TE_POST;
      g_te.phaseAt = now;
      Logf("te: round %d over (%s) -- %s; ships left %d-%d; score %d-%d", g_te.round, why,
           winner ? (winner == 1 ? "team 1 wins it" : "team 2 wins it") : "draw", alive[0], alive[1], g_te.wins[0],
           g_te.wins[1]);
      g_te.postPending = true; // sent on the next tick, see TeSendPostRoundEnd
      int champ = g_te.wins[0] >= g_te.rule ? 1 : g_te.wins[1] >= g_te.rule ? 2 : 0;
      if (champ) {
        g_te.phase = TE_DONE;
        g_te.endPending = true;
        gs[OFF_GS_WINNING_TEAM] = (uint8_t)champ;
        Logf("te: team %d wins the match %d-%d -- ending it after the round result", champ, g_te.wins[0],
             g_te.wins[1]);
        if (alive[2 - champ] == 0 && g_te.lastKiller)
          AwardManOfTheDay(g_te.lastKiller, champ, "last kill of the deciding round");
      }
      break;
    }
    case TE_POST:
      if (now - g_te.phaseAt >= (DWORD)TeSeconds(gm, OFF_GM_TE_POST_ROUND, 8) * 1000) {
        g_te.phase = TE_PRE;
        g_te.phaseAt = now;
        TeRestoreShips(gs);
        g_te.refilled = g_te.keptShips = 0;
        Logf("te: round %d -- %d bot ship(s) of the last round removed", g_te.round + 1, TeRemoveBots(gm, 0));
        // On for this tick only: the bot balance (PlayersTick, after this)
        // needs it to fit the bot slots to the players who came or left. The
        // respawn times keep the game's own tick from spawning before the
        // refill does.
        for (int i = 0, n = TeBotSlots(gm); i < n; ++i) {
          TeBot b;
          if (TeBotAt(gm, i, &b))
            *(float *)(b.pri + OFF_NPC_PRI_RESPAWN) = 5.f;
        }
        gm[OFF_GM_ENABLE_SPAWN_AI] = 1;
        TeSendAll(gs, L"ClientPreRoundStart", TeSeconds(gm, OFF_GM_TE_PRE_ROUND, 10), 0);
      }
      break;
    case TE_PRE: {
      TeRefillTick(gm);
      int want[2], have[2];
      TeCountBots(gm, want, have);
      DWORD pre = (DWORD)TeSeconds(gm, OFF_GM_TE_PRE_ROUND, 10) * 1000;
      bool full = have[0] >= want[0] && have[1] >= want[1];
      bool allReady = now - g_te.phaseAt >= 2000 && TeAllReady(gs);
      if ((full && (allReady || now - g_te.phaseAt >= pre)) || now - g_te.phaseAt >= pre + TE_REFILL_GRACE_MS) {
        Logf("te: round %d -- bots at the start: team 1 %d of %d, team 2 %d of %d (%d spawned, %d of them the "
             "winners' same ships)%s", g_te.round + 1, have[0], want[0], have[1], want[1], g_te.refilled,
             g_te.keptShips, full ? "" : " -- NOT FULL, started anyway");
        if (allReady && now - g_te.phaseAt < pre)
          Logf("te: every human is ready -- round %d starts %u s early", g_te.round + 1,
               (unsigned)((pre - (now - g_te.phaseAt)) / 1000));
        uint8_t *pcs[16];
        int n = TeHumanPCs(gs, pcs, 16), atStart = 0;
        bool swap = TeSidesSwapped();
        uint8_t *side[2][16];
        int nSide[2] = {0, 0}, next[2] = {0, 0};
        if (TeSpawnsEnabled())
          for (int t = 1; t <= 2; ++t)
            nSide[t - 1] = TeSideStarts(swap ? 3 - t : t, side[t - 1], 16);
        for (int i = 0; i < n; ++i) {
          __try {
            TeApplyKeep(pcs[i]);
            int team = TePcTeam(pcs[i]);
            uint8_t *start = team && nSide[team - 1] ? side[team - 1][next[team - 1]++ % nSide[team - 1]] : nullptr;
            if (start && TeSpawnAt(pcs[i], start))
              ++atStart;
            else
              ((tPcVoid)(g_base + RVA_REPLACE_SHIP_NEW_ROUND))(pcs[i]);
          } __except (EXCEPTION_EXECUTE_HANDLER) {
            Logf("te: EXCEPTION putting %p back in a ship", pcs[i]);
          }
        }
        Logf("te: %d players put back in a ship for round %d -- %d at their side's TE starts (sides %s; %d / %d "
             "starts), %d near their own position", n, g_te.round + 1, atStart, swap ? "swapped" : "as placed",
             nSide[0], nSide[1], n - atStart);
        TeStartRound(gm, gs, now);
      }
      break;
    }
    default:
      break;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("te: EXCEPTION in the round tick");
  }
}

// Fighters only while eliminated. Measured in the first live TE match
// (2026-10-25): with the jets filter on, the player's capital loadout was
// refused once ("ActivateLoadout | Loadout [...] is not valid", host 22:58:22)
// and they flew a respawn jet -- but when the jet was lost, the next respawn
// was the capital ship again: something on the respawn path clears or bypasses
// the filter (the client's own respawn steps call ClearLoadoutFilter 0x33CF50).
// So the filter is checked where the ship is made, AYPlayerController::
// SpawnPlayer (0x5998A0, one argument): missing, or the active loadout not
// valid under it (0x33C680), it is applied again, which activates the first
// fighter (SetLoadoutsFilter). Installed on TE hosts only.
static tSpawnPlayer g_origTeSpawnPlayer = nullptr;
static bool HostIsTE() {
  const wchar_t *cmd = GetCommandLineW();
  return cmd && wcsstr(cmd, L"-GameMode=TE ") != nullptr;
}
static bool TeIsEliminated(void *pc) {
  for (auto &e : g_te.elim)
    if (e.pc && e.pc == pc)
      return true;
  return false;
}
static void __fastcall HookTeSpawnPlayer(void *pc) {
  __try {
    if (g_te.gm && g_te.phase == TE_ROUND && TeIsEliminated(pc)) {
      uint8_t *gs = TeGameState((uint8_t *)g_te.gm);
      uint8_t *mgr = (uint8_t *)TeLoadoutManager(pc);
      void *filter = gs ? *(void **)(gs + OFF_GS_TE_FIGHTER_FILTER) : nullptr;
      if (mgr && filter && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8)) {
        void *have = *(void **)(mgr + OFF_LOADOUT_MGR_FILTER);
        void *active = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
        bool valid = active && ((tLoadoutGate)(g_base + RVA_LOADOUT_IS_REGISTERED))(mgr, active);
        if (have != filter || !valid) {
          if (have == filter)
            ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, nullptr);
          ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, filter);
        }
        Logf("te: round %d -- respawn of eliminated %p: filter %s, %s loadout %p -> %s %p", g_te.round, pc,
             have == filter ? "still on" : "WAS CLEARED", valid ? "valid" : "invalid", active,
             have != filter || !valid ? "re-filtered, now" : "kept", *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE));
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("te: EXCEPTION checking a respawn");
  }
  g_origTeSpawnPlayer(pc);
}

// The winner by rounds won (EndMatch and the match timer recompute it from kills).
static void TeFixLeader(uint8_t *gm) {
  if (g_te.gm != gm || (!g_te.wins[0] && !g_te.wins[1]))
    return;
  uint8_t *gs = TeGameState(gm);
  if (!gs)
    return;
  uint8_t byKills = gs[OFF_GS_WINNING_TEAM];
  gs[OFF_GS_WINNING_TEAM] = g_te.wins[0] > g_te.wins[1] ? 1 : g_te.wins[1] > g_te.wins[0] ? 2 : 3;
  if (gs[OFF_GS_WINNING_TEAM] != byKills)
    Logf("te: leader by rounds %d (%d-%d), was %d by kills", gs[OFF_GS_WINNING_TEAM], g_te.wins[0], g_te.wins[1],
         byKills);
}

// ---------------------------------------------------------------------------
// Escalation: a custom Team Deathmatch (operator 2026-11-04: "a team death
// match were u start as fighters and can upgrade to other ship types if u have
// set amount of points"). NOT an original mode -- the rules are ours; the
// mechanics are the game's own. Hosted as ?game=TDM with -GameMode=Escalation
// (mmogbrain DN_ESCALATION_QUEUE names the client queue that runs it, e.g.
// BC = Proving Grounds), so the clients and the scoring table see a TDM.
//
// The ladder, by the player's match score (PRI m_score +0x7FC; a TDM kill is
// 35-95, an assist 35), counted from a base that a lost ship moves:
//     0  fighters only (the respawn jets)
//    50  light ships
//   150  medium ships
//   300  heavy ships
//   500  the dreadnoughts (all three sizes; their own level and 500 are ours,
//        operator 2026-11-04)
// A destroyed ship drops the player two levels below that ship's (operator
// 2026-11-04: "go 2 ship class lower ... from a dreadnought to a destroyer"):
// dreadnought -> medium, heavy -> light, medium/light -> fighter. The points
// then count on from that level's threshold. It replaced "a destroyed ship
// puts you back in a fighter" (same day). A destroyed fighter keeps the points
// (our rule).
// A player whose fleet has nothing at their level may fly their smallest ships
// once out of the fighter (our rule: a fleet of five heavies would otherwise
// stay a fighter until 300).
//
// The game's parts, verified in the exe (2026-11-04):
//   - Fighters: the jets filter /Game/Generic/Loadouts/Filter/
//     VH_LoadoutFilter_Jets_DA (TE's and Havoc's respawn filter). TDM's game
//     state has none, so it is loaded here (StaticLoadObject 0xD78110). Its
//     loadouts are per manager: LoadLoadoutFilterLoadouts 0x34F4F0(mgr,
//     filter) rebuilds filter +0x40 from m_specialLoadouts (+0x60) as objects
//     outered to that manager, which SetLoadoutsFilter 0x35B090 then adds
//     (type 4) and activates.
//   - Ship sizes: UYLoadoutManager's validity gate 0x33C680 checks the
//     loadout's EYShipClass (+0xD8) against the filter's per-class bytes
//     (+0x29 dreadnought, +0x2D assault, +0x31 scout, +0x35 sniper, +0x39
//     support, each followed by light/medium/heavy). After the fighter the
//     filter is cleared and the hook on that gate refuses ships above the
//     player's level, which keeps a pick from the ship screen to what is
//     unlocked (the client draws every fleet ship; a refused pick keeps the
//     ship the player had).
//   - Out of the fighter: ReplaceShipWithActiveLoadoutForNewRound 0x590B80 (as
//     TE's rounds and Havoc's wave ends) swaps a living jet for the ship.
//     Higher levels take effect at the next respawn.
// Bots fly their usual ships. NOT verified live: all of it.
#define ESC_STATIC_LOAD_OBJECT 0xD78110
#define RVA_LOAD_FILTER_LOADOUTS 0x34F4F0
#define OFF_LOADOUT_MGR_ENTRIES 0x108 // {TArray loadouts, ..., uint8 type +0x28}, 0x30 each
#define OFF_LOADOUT_CLASS 0xD8
#define OFF_FILTER_LOADOUTS 0x40
typedef void(__fastcall *tLoadFilterLoadouts)(void *mgr, void *filter);
#define ESC_TOP_LEVEL 4
#define ESC_DEATH_DROP 2
static const int kEscLevelScore[ESC_TOP_LEVEL + 1] = {0, 50, 150, 300, 500};
struct EscPlayer {
  void *pc, *mgr;
  int level; // by score since base, 0-ESC_TOP_LEVEL
  int cap;   // the biggest ship class level allowed, 0 = fighters
  int base;  // the score the ladder counts from (moved by a lost ship)
  bool seen;
};
static EscPlayer g_esc[16];
static tSpawnPlayer g_origEscSpawnPlayer = nullptr;
static void *g_escJets = nullptr;

static bool HostIsEscalation() {
  static int s_is = -1;
  if (s_is < 0) {
    const wchar_t *cmd = GetCommandLineW();
    s_is = cmd && wcsstr(cmd, L"-GameMode=Escalation ") ? 1 : 0;
  }
  return s_is == 1;
}
// The level an EYShipClass needs: light 1 (1-5), medium 2, heavy 3; the
// dreadnoughts (1, 6, 7) all 4.
static int EscClassLevel(int cls) {
  if (cls == 1 || cls == 6 || cls == 7)
    return 4;
  if (cls >= 1 && cls <= 5)
    return 1;
  return cls % 2 == 0 ? 2 : 3; // 8/10/12/14 medium, 9/11/13/15 heavy
}
static const char *EscLevelName(int level) {
  static const char *const k[] = {"fighters", "light ships", "medium ships", "heavy ships", "dreadnoughts"};
  return level >= 0 && level <= ESC_TOP_LEVEL ? k[level] : "?";
}
static EscPlayer *EscByMgr(void *mgr) {
  for (EscPlayer &e : g_esc)
    if (e.pc && e.mgr == mgr)
      return &e;
  return nullptr;
}
static EscPlayer *EscFor(void *pc) {
  for (EscPlayer &e : g_esc)
    if (e.pc == pc)
      return &e;
  void *mgr = HavocLoadoutManager(pc);
  if (!mgr)
    return nullptr;
  for (EscPlayer &e : g_esc)
    if (!e.pc) {
      e = EscPlayer{pc, mgr, 0, 0, 0, true};
      Logf("escalation: %p joins as a fighter (loadout manager %p)", pc, mgr);
      return &e;
    }
  return nullptr;
}

// The jets filter, loaded once (game thread: the timer and SpawnPlayer).
static void *EscJetsFilter() {
  static bool s_tried = false;
  if (g_escJets || s_tried)
    return g_escJets;
  s_tried = true;
  UObjectMin *uclass = ResolveUClassClass();
  FUObjectArrayMin *arr = GObjects();
  UObjectMin *filterClass = nullptr;
  if (uclass && IsReadable(arr, sizeof(*arr)))
    for (int32_t i = 0; i < arr->NumElements && !filterClass; ++i) {
      __try {
        UObjectMin *o = arr->Objects[i].Object;
        if (o && o->Class == uclass) {
          const char *n = NameText(o->Name);
          if (n && !strcmp(n, "YLoadoutFilter"))
            filterClass = o;
        }
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
    }
  if (filterClass) {
    __try {
      g_escJets = ((tStaticLoadClass)(g_base + ESC_STATIC_LOAD_OBJECT))(
          filterClass, nullptr, L"/Game/Generic/Loadouts/Filter/VH_LoadoutFilter_Jets_DA.VH_LoadoutFilter_Jets_DA",
          nullptr, 0, nullptr, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      g_escJets = nullptr;
    }
    if (g_escJets)
      PinToRootSet((UObjectMin *)g_escJets);
  }
  Logf("escalation: jets filter %p (class YLoadoutFilter %p)%s", g_escJets, filterClass,
       g_escJets ? "" : " -- NOT LOADED, players keep their ships");
  return g_escJets;
}

// The gate: the game's answer, then nothing above the player's level.
static bool __fastcall HookEscGate(void *mgr, void *loadout) {
  bool ok = g_origLoadoutGate(mgr, loadout);
  if (!ok || !loadout)
    return ok;
  EscPlayer *e = EscByMgr(mgr);
  if (!e || e->cap == 0)
    return ok; // a fighter: the jets filter decides
  int cls = ((uint8_t *)loadout)[OFF_LOADOUT_CLASS];
  return cls < 1 || cls > 15 || EscClassLevel(cls) <= e->cap;
}

// Calls fn on every loadout the player brought (manager entries of type 2).
template <typename F> static void EscForEachShip(uint8_t *mgr, F fn) {
  if (!IsReadable(mgr + OFF_LOADOUT_MGR_ENTRIES, 12))
    return;
  uint8_t *entries = *(uint8_t **)(mgr + OFF_LOADOUT_MGR_ENTRIES);
  int n = *(int32_t *)(mgr + OFF_LOADOUT_MGR_ENTRIES + 8);
  if (n <= 0 || n > 64 || !IsReadable(entries, (size_t)n * 0x30))
    return;
  for (int i = 0; i < n; ++i) {
    uint8_t *en = entries + i * 0x30;
    void **los = *(void ***)en;
    int cnt = *(int32_t *)(en + 8);
    if (en[0x28] != 2 || cnt <= 0 || cnt > 64 || !IsReadable(los, (size_t)cnt * 8))
      continue;
    for (int k = 0; k < cnt; ++k)
      if (los[k] && IsReadable((uint8_t *)los[k] + OFF_LOADOUT_CLASS, 1)) {
        int cls = ((uint8_t *)los[k])[OFF_LOADOUT_CLASS];
        if (cls >= 1 && cls <= 15)
          fn(los[k], cls);
      }
  }
}

static void EscSetLevel(EscPlayer *e, int level) {
  e->level = level;
  int smallest = ESC_TOP_LEVEL + 1;
  EscForEachShip((uint8_t *)e->mgr, [&](void *, int cls) {
    if (EscClassLevel(cls) < smallest)
      smallest = EscClassLevel(cls);
  });
  e->cap = level == 0 ? 0 : (smallest <= ESC_TOP_LEVEL && smallest > level ? smallest : level);
}

// A fighter: the jets filter on, its loadouts made for this manager.
static void EscApplyJets(void *pc, EscPlayer *e) {
  uint8_t *mgr = (uint8_t *)e->mgr;
  uint8_t *jets = (uint8_t *)EscJetsFilter();
  if (!jets || !IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8))
    return;
  void *have = *(void **)(mgr + OFF_LOADOUT_MGR_FILTER);
  void *active = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
  bool valid = active && ((tLoadoutGate)(g_base + RVA_LOADOUT_IS_REGISTERED))(mgr, active);
  if (have == jets && valid)
    return;
  if (have == jets)
    ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, nullptr);
  int made = IsReadable(jets + OFF_FILTER_LOADOUTS, 12) ? *(int32_t *)(jets + OFF_FILTER_LOADOUTS + 8) : 0;
  UObjectMin *first = made > 0 ? **(UObjectMin ***)(jets + OFF_FILTER_LOADOUTS) : nullptr;
  if (!first || !IsReadable(first, sizeof(*first)) || first->Outer != (UObjectMin *)mgr)
    ((tLoadFilterLoadouts)(g_base + RVA_LOAD_FILTER_LOADOUTS))(mgr, jets);
  ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, jets);
  void *now = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
  Logf("escalation: %p a fighter -- filter %s, %d jet loadout(s), active %p -> %p %s", pc,
       have == jets ? "re-applied" : "applied", IsReadable(jets + OFF_FILTER_LOADOUTS, 12) ?
       *(int32_t *)(jets + OFF_FILTER_LOADOUTS + 8) : -1, active, now,
       now && IsReadable(now, sizeof(UObjectMin)) ? NameText(((UObjectMin *)now)->Name) : "none");
}

// Past the fighter: no filter, and an active ship the player may fly -- the
// biggest one allowed when the current one is not.
static void EscApplyShips(void *pc, EscPlayer *e) {
  uint8_t *mgr = (uint8_t *)e->mgr;
  if (!IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8))
    return;
  void *had = *(void **)(mgr + OFF_LOADOUT_MGR_FILTER);
  if (had)
    ((tSetLoadoutsFilter)(g_base + RVA_SET_LOADOUTS_FILTER))(mgr, nullptr);
  void *active = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
  tLoadoutGate gate = (tLoadoutGate)(g_base + RVA_LOADOUT_IS_REGISTERED);
  if (active && gate(mgr, active)) {
    if (had)
      Logf("escalation: %p filter cleared, keeps ship %p (class %u)", pc, active,
           ((uint8_t *)active)[OFF_LOADOUT_CLASS]);
    return;
  }
  void *best = nullptr;
  int bestLevel = 0;
  EscForEachShip(mgr, [&](void *lo, int cls) {
    if (EscClassLevel(cls) > bestLevel && gate(mgr, lo)) {
      best = lo;
      bestLevel = EscClassLevel(cls);
    }
  });
  if (best)
    ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, best, 1);
  void *now = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
  Logf("escalation: %p level %d (%s, cap %d): ship %p -> %p (%s, class %u)%s", pc, e->level,
       EscLevelName(e->level), e->cap, active, now,
       now && IsReadable(now, sizeof(UObjectMin)) ? NameText(((UObjectMin *)now)->Name) : "none",
       now && IsReadable((uint8_t *)now + OFF_LOADOUT_CLASS, 1) ? ((uint8_t *)now)[OFF_LOADOUT_CLASS] : 0,
       best ? "" : " -- NO SHIP IN THE FLEET FITS");
}

static bool EscIsHuman(void *pc) {
  uint8_t *p = (uint8_t *)pc;
  return IsReadable(p, OFF_PC_NETCONNECTION + 8) && ClassChainContains((UObjectMin *)p, "PlayerController") &&
         *(void **)(p + OFF_PC_NETCONNECTION);
}

static void __fastcall HookEscSpawnPlayer(void *pc) {
  __try {
    if (EscPlayer *e = EscIsHuman(pc) ? EscFor(pc) : nullptr) {
      if (e->level == 0)
        EscApplyJets(pc, e);
      else
        EscApplyShips(pc, e);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("escalation: EXCEPTION before the spawn of %p", pc);
  }
  g_origEscSpawnPlayer(pc);
}

// AYGameMode::SpawnDefaultPawn (0x382530-0x382603: gm, pc, loadout, location,
// rotation; returns the pawn) -- EVERY spawn: both callers (0x3827D0,
// 0x382870) pass the loadout they looked up. The first spawn from orbit does
// not go through SpawnPlayer (live 2026-11-04 17:28:59: "Spawning a pawn for
// player", no SpawnPlayer). The player's level decides the active loadout,
// and that is what spawns. Should a jet fail to spawn (its ship class not
// loaded yet: "Could not find valid ship class", null pawn), the ship the
// game chose spawns instead.
#define RVA_GM_SPAWN_DEFAULT_PAWN 0x382530
typedef void *(__fastcall *tSpawnDefaultPawn)(void *gm, void *pc, void *loadout, void *loc, void *rot);
static tSpawnDefaultPawn g_origEscSpawnDefaultPawn = nullptr;
static void *__fastcall HookEscSpawnDefaultPawn(void *gm, void *pc, void *loadout, void *loc, void *rot) {
  void *use = loadout;
  __try {
    if (EscPlayer *e = EscIsHuman(pc) ? EscFor(pc) : nullptr) {
      if (e->level == 0)
        EscApplyJets(pc, e);
      else
        EscApplyShips(pc, e);
      uint8_t *mgr = (uint8_t *)e->mgr;
      void *active = IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8) ? *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE) : nullptr;
      if (active)
        use = active;
      Logf("escalation: %p spawns at level %d -- game chose %p (class %u), spawning %p (%s, class %u)", pc, e->level,
           loadout, loadout && IsReadable((uint8_t *)loadout + OFF_LOADOUT_CLASS, 1) ? ((uint8_t *)loadout)[OFF_LOADOUT_CLASS] : 0,
           use, use && IsReadable(use, sizeof(UObjectMin)) ? NameText(((UObjectMin *)use)->Name) : "?",
           use && IsReadable((uint8_t *)use + OFF_LOADOUT_CLASS, 1) ? ((uint8_t *)use)[OFF_LOADOUT_CLASS] : 0);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("escalation: EXCEPTION choosing the spawn of %p", pc);
    use = loadout;
  }
  void *pawn = g_origEscSpawnDefaultPawn(gm, pc, use, loc, rot);
  if (!pawn && use != loadout) {
    Logf("escalation: %p -- loadout %p did not spawn, falling back to %p", pc, use, loadout);
    pawn = g_origEscSpawnDefaultPawn(gm, pc, loadout, loc, rot);
  }
  return pawn;
}

// A ship (EYShipClass 1-15, not a respawn jet) destroyed: ESC_DEATH_DROP levels
// below that ship's (no higher than the player's own level: a fleet's smallest
// ships may be above it), and the points count on from that level's threshold.
// Called from the TDM kill hook (0x375F30) before the original runs, while the
// pawn is whole.
static void EscOnShipKilled(void *victimCtrl, void *victimPawn) {
  if (!HostIsEscalation() || !victimCtrl || !victimPawn)
    return;
  EscPlayer *e = nullptr;
  for (EscPlayer &x : g_esc)
    if (x.pc && x.pc == victimCtrl)
      e = &x;
  uint8_t *pawn = (uint8_t *)victimPawn;
  if (!e || !IsReadable(pawn + OFF_PAWN_SHIP_CLASS, 1))
    return;
  int cls = pawn[OFF_PAWN_SHIP_CLASS];
  uint8_t *pri = IsReadable((uint8_t *)victimCtrl + OFF_PC_PLAYER_STATE, 8)
                     ? *(uint8_t **)((uint8_t *)victimCtrl + OFF_PC_PLAYER_STATE) : nullptr;
  int score = pri && IsReadable(pri + OFF_PRI_SCORE, 4) ? *(int32_t *)(pri + OFF_PRI_SCORE) : e->base;
  if (cls < 1 || cls > 15) {
    Logf("escalation: %p lost a fighter (class %d) at score %d -- keeps level %d", victimCtrl, cls, score - e->base,
         e->level);
    return;
  }
  int from = EscClassLevel(cls) < e->level ? EscClassLevel(cls) : e->level;
  int to = from > ESC_DEATH_DROP ? from - ESC_DEATH_DROP : 0;
  e->base = score - kEscLevelScore[to];
  Logf("escalation: %p lost its ship (class %d, level %d) at level %d -> level %d (%s), points count from %d",
       victimCtrl, cls, EscClassLevel(cls), e->level, to, EscLevelName(to), score - kEscLevelScore[to]);
  EscSetLevel(e, to); // the next spawn applies it: the jets filter at 0, else the biggest ship allowed
}

// On the game-mode timer: score -> level; a fighter reaching 50 gets a ship.
// A fighter's filter goes on as soon as the player is seen, so the jets'
// assets load before the first spawn (17:28:36 seen, 17:28:59 spawned live).
static void EscalationTick(uint8_t *gm) {
  if (!HostIsEscalation())
    return;
  __try {
    EscJetsFilter();
    uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
    if (!gs || !IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
      return;
    uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
    int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
    if (count <= 0 || count > 256 || !IsReadable(arr, (size_t)count * 8))
      return;
    for (EscPlayer &e : g_esc)
      e.seen = false;
    for (int i = 0; i < count; ++i) {
      uint8_t *pri = arr[i];
      if (!IsReadable(pri, OFF_PRI_SCORE + 4))
        continue;
      uint8_t *pc = *(uint8_t **)(pri + OFF_ACTOR_OWNER);
      if (!IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
          !*(void **)(pc + OFF_PC_NETCONNECTION))
        continue;
      EscPlayer *e = EscFor(pc);
      if (!e)
        continue;
      e->seen = true;
      // Only when the filter is off (the spawn hooks also re-check the
      // active loadout): a filter whose jets could not be made would be
      // re-applied every second.
      if (e->level == 0 && IsReadable((uint8_t *)e->mgr + OFF_LOADOUT_MGR_FILTER, 8) &&
          *(void **)((uint8_t *)e->mgr + OFF_LOADOUT_MGR_FILTER) != g_escJets)
        EscApplyJets(pc, e);
      int score = *(int32_t *)(pri + OFF_PRI_SCORE) - e->base;
      int level = 0;
      while (level < ESC_TOP_LEVEL && score >= kEscLevelScore[level + 1])
        ++level;
      if (level <= e->level)
        continue;
      int was = e->level;
      EscSetLevel(e, level);
      Logf("escalation: %p score %d -> level %d, %s unlocked (cap %d)", pc, score, level, EscLevelName(level), e->cap);
      if (was != 0)
        continue;
      // Out of the fighter now, if one is flying.
      EscApplyShips(pc, e);
      uint8_t *pawn = IsReadable(pc + OFF_CONTROLLER_PAWN, 8) ? *(uint8_t **)(pc + OFF_CONTROLLER_PAWN) : nullptr;
      if (pawn && IsReadable(pawn + OFF_PAWN_STATE, 1) && pawn[OFF_PAWN_STATE] != 2 && pawn[OFF_PAWN_STATE] != 3 &&
          pawn[OFF_PAWN_SHIP_CLASS] > 15) {
        ((tPcVoid)(g_base + RVA_REPLACE_SHIP_NEW_ROUND))(pc);
        void *now = IsReadable(pc + OFF_CONTROLLER_PAWN, 8) ? *(void **)(pc + OFF_CONTROLLER_PAWN) : nullptr;
        Logf("escalation: %p fighter %p replaced -> %p %s", pc, pawn, now, now ? ClassNameOf(now) : "none");
      }
    }
    for (EscPlayer &e : g_esc)
      if (e.pc && !e.seen)
        e = EscPlayer{};
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("escalation: EXCEPTION on the timer");
  }
}

// ---------------------------------------------------------------------------
// Havoc team HUD (stage 4, 2026-10-19). AYGameState_Havoc::
// ClientHavocPlayersChanged(teamsInfo) (thunk 0x745410, NetMulticast) carries
// ONE YHavocHUDTeamInfo of parallel arrays (0x38 bytes: +0x08 TArray<FString>
// m_playerID, +0x18 TArray<int32> m_classID, +0x28 TArray<uint8>
// m_eliminated -- the thunk's copy); its _Implementation (GS vtable +0x888 =
// 0x3689E0) hands the class and eliminated arrays to the HUD's team list
// (0x5598B0). The client's own refresh (AYHUD::UpdateHavocTeamState 0x562C00)
// builds the same two arrays from the player states (class = PRI +0x941;
// eliminated when it is 0x10 or 0x13-0x15), but nothing on a login-less host
// marks a player eliminated there, so the director sends the list itself:
// one entry per connected player in PlayerArray order, the class the client
// would read, eliminated from HavocTrackEliminations. Offsets are read from the
// struct's reflection when found (logged once), else the thunk's.
// GUESS: m_playerID is left empty -- the implementation does not read it.
static void HavocTeamInfoLayout(UObjectMin *structProp, int *offId, int *offClass, int *offElim) {
  static int s_id = -1, s_class = -1, s_elim = -1, s_done = 0;
  if (!s_done && structProp) {
    s_done = 1;
    for (int k = 0x70; k <= 0x80; k += 8) {
      UObjectMin *st = IsReadable((uint8_t *)structProp + k, 8) ? *(UObjectMin **)((uint8_t *)structProp + k) : nullptr;
      if (!st || !IsReadable(st, 0x40) || strcmp(ClassNameOf(st), "ScriptStruct"))
        continue;
      for (UObjectMin *f = *(UObjectMin **)((uint8_t *)st + 0x38); f && IsReadable(f, 0x58);
           f = *(UObjectMin **)((uint8_t *)f + 0x28)) {
        const char *n = NameText(f->Name);
        int off = (int)*(uint32_t *)((uint8_t *)f + 0x50);
        if (n && !strcmp(n, "m_playerID")) s_id = off;
        else if (n && !strcmp(n, "m_classID")) s_class = off;
        else if (n && !strcmp(n, "m_eliminated")) s_elim = off;
      }
      Logf("havoc: YHavocHUDTeamInfo (struct at UStructProperty +0x%X): m_playerID +0x%X, m_classID +0x%X, "
           "m_eliminated +0x%X", k, s_id, s_class, s_elim);
      break;
    }
  }
  *offId = s_id >= 0 ? s_id : 0x08;
  *offClass = s_class >= 0 ? s_class : 0x18;
  *offElim = s_elim >= 0 ? s_elim : 0x28;
}

struct HavocTeamInfoArgs {
  int32_t classes[16];
  uint8_t elim[16];
  int n;
};
static void FillTeamInfo(uint8_t *parms, const char *pc, const char *pn, uint32_t off, void *ctx) {
  HavocTeamInfoArgs *a = (HavocTeamInfoArgs *)ctx;
  if (strcmp(pc, "StructProperty") || off + 0x38 > 256)
    return;
  extern UObjectMin *g_hvcTeamInfoProp;
  int oId, oClass, oElim;
  HavocTeamInfoLayout(g_hvcTeamInfoProp, &oId, &oClass, &oElim);
  uint8_t *s = parms + off;
  *(void **)(s + oId) = nullptr; // TArray<FString>: empty
  *(int32_t *)(s + oId + 8) = 0;
  *(int32_t *)(s + oId + 12) = 0;
  *(void **)(s + oClass) = a->classes;
  *(int32_t *)(s + oClass + 8) = a->n;
  *(int32_t *)(s + oClass + 12) = a->n;
  *(void **)(s + oElim) = a->elim;
  *(int32_t *)(s + oElim + 8) = a->n;
  *(int32_t *)(s + oElim + 12) = a->n;
}
UObjectMin *g_hvcTeamInfoProp = nullptr;

// Sends the team list when it changed (players, classes or eliminations).
static void HavocSendTeamInfo(uint8_t *gs, bool force) {
  if (!IsReadable(gs + OFF_GS_PLAYER_ARRAY, 16))
    return;
  uint8_t **arr = *(uint8_t ***)(gs + OFF_GS_PLAYER_ARRAY);
  int count = *(int32_t *)(gs + OFF_GS_PLAYER_ARRAY + 8);
  if (count < 0 || count > 256 || (count && !IsReadable(arr, (size_t)count * 8)))
    return;
  HavocTeamInfoArgs a = {};
  for (int i = 0; i < count && a.n < 16; ++i) {
    uint8_t *pri = arr[i];
    if (!IsReadable(pri, 0x948) || !ClassChainContains((UObjectMin *)pri, "YPlayerReplicationInfo"))
      continue;
    uint8_t *pc = IsReadable(pri + OFF_ACTOR_OWNER, 8) ? *(uint8_t **)(pri + OFF_ACTOR_OWNER) : nullptr;
    if (!pc || !IsReadable(pc, OFF_PC_NETCONNECTION + 8) || !ClassChainContains((UObjectMin *)pc, "PlayerController") ||
        !*(void **)(pc + OFF_PC_NETCONNECTION))
      continue;
    a.classes[a.n] = pri[0x941];
    a.elim[a.n] = HavocIsEliminated(pc) ? 1 : 0;
    ++a.n;
  }
  static uint32_t s_lastSig = 0xFFFFFFFF;
  uint32_t sig = (uint32_t)a.n * 2654435761u;
  for (int i = 0; i < a.n; ++i)
    sig = (sig ^ (uint32_t)(a.classes[i] << 1 | a.elim[i])) * 16777619u;
  if (!force && sig == s_lastSig)
    return;
  s_lastSig = sig;
  if (!g_hvcTeamInfoProp) {
    FNameMin n = {};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, L"ClientHavocPlayersChanged", 1);
    void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(gs, *(uint64_t *)&n);
    g_hvcTeamInfoProp = fn && IsReadable((uint8_t *)fn + 0x40, 8) ? *(UObjectMin **)((uint8_t *)fn + 0x38) : nullptr;
  }
  bool sent = CallNamed(gs, L"ClientHavocPlayersChanged", FillTeamInfo, &a);
  int out = 0;
  for (int i = 0; i < a.n; ++i)
    out += a.elim[i];
  Logf("havoc: team HUD -> %d player(s), %d eliminated%s", a.n, out, sent ? "" : " -- ClientHavocPlayersChanged NOT FOUND");
}

// The reflected property at byte offset off of obj's class chain: its name
// and PropertyFlags (UProperty +0x38; CPF_Net = 0x20). For logging.
static const char *PropAt(UObjectMin *obj, int off, uint64_t *flags) {
  *flags = 0;
  if (!IsReadable(obj, sizeof(UObjectMin)))
    return nullptr;
  for (UObjectMin *cls = obj->Class; cls && IsReadable(cls, 0x40); cls = *(UObjectMin **)((uint8_t *)cls + OFF_USTRUCT_SUPER))
    for (UObjectMin *f = *(UObjectMin **)((uint8_t *)cls + 0x38); f && IsReadable(f, 0x58); f = *(UObjectMin **)((uint8_t *)f + 0x28))
      if (*(int32_t *)((uint8_t *)f + 0x50) == off && strcmp(ClassNameOf(f), "Function")) {
        *flags = *(uint64_t *)((uint8_t *)f + 0x38);
        return NameText(f->Name);
      }
  return nullptr;
}

// Havoc HUD wave progress. AYGameState_Havoc::ClientUpdateWaveProgress
// (NetMulticast, no parameters; thunk 0x747D60 -> GS vtable 0x2E9C9A0 +0x8A8
// = 0x369600) reads the client's replicated copy of m_wavesReached (+0x2024),
// m_maxWaveEnemies (+0x1F44), m_numEnemiesKilledThisWave (+0x1F40) and +0x1F54,
// adds the DN_HavocBossWaves_DT flag, and hands them to the HUD (0x5598F0 ->
// UI_HUD_GameModeHavoc_WBP BP_SetWaveProgress: the "WAVE n" text and the kill
// progress bar). Its only sender was the server build, so the bar never moved
// and wave 1 never got a number (the client sets the next wave's number only
// on entering UpgradeSelection, ClientHavocStateChanged 0x536820).
// Sent when the values change, during WaveInProgress and WaveComplete only:
// in UpgradeSelection the HUD shows the NEXT wave, which this would overwrite.
// The values must have replicated before the RPC lands (an RPC goes out at
// once, properties at the next net update), so a change is sent one director
// tick (1 s) after it is seen, if it held.
// GUESS: when the original server sent it (per kill, per spawn?) is unknown.
static void HavocSendWaveProgress(uint8_t *gs, int phase) {
  static const int kOffs[4] = {OFF_HVC_GS_WAVES_REACHED, OFF_HVC_GS_MAX_WAVE_ENEMIES, OFF_HVC_GS_KILLED, 0x1F54};
  static void *s_logged = nullptr;
  if (s_logged != gs) {
    s_logged = gs;
    for (int off : kOffs) {
      uint64_t fl = 0;
      const char *n = PropAt((UObjectMin *)gs, off, &fl);
      Logf("havoc: wave progress field +0x%X = %s, flags 0x%llX (%s)", off, n ? n : "?", (unsigned long long)fl,
           fl & 0x20 ? "replicated" : "NOT replicated");
    }
  }
  static uint64_t s_seen = ~0ull, s_sent = ~0ull;
  if (phase != 2 && phase != 3) {
    s_seen = ~0ull;
    return;
  }
  uint64_t sig = 0;
  for (int off : kOffs)
    sig = sig << 16 | (uint16_t)*(int32_t *)(gs + off);
  bool held = sig == s_seen;
  s_seen = sig;
  if (!held || sig == s_sent)
    return;
  s_sent = sig;
  bool ok = CallNamed(gs, L"ClientUpdateWaveProgress", nullptr, nullptr);
  Logf("havoc: wave progress -> wave %d, killed %d of %d (+%d)%s", *(int32_t *)(gs + kOffs[0]),
       *(int32_t *)(gs + kOffs[2]), *(int32_t *)(gs + kOffs[1]), *(int32_t *)(gs + kOffs[3]),
       ok ? "" : " -- ClientUpdateWaveProgress NOT SENT");
}

// Havoc next-wave countdown. AYGameState_Havoc::ClientUpdateTimeToNextWave
// (int; thunk 0x747CD0 -> GS vtable +0x890 = 0x369580) feeds the upgrade
// menu's wave info (0x5598D0 -> UI_HUD_HavocProgressionMenu_WaveInfo_WBP
// BP_SetTimeUntilNextWave: "wave begins in {seconds}") and the controller.
// The widget has no timer of its own -- it shows the number it is given and
// hides the line on -1 (BP_GetTimeLeftHideTimerValue 0x2A1FC50 = `or eax, -1`)
// -- so the server sent it every second. Never sent before: no countdown.
// GUESS: whether the original counted to WaveStarting (here) or to the
// enemies' arrival (+m_waveStartDelayDuration) is unknown.
static void FillTimeToNextWave(uint8_t *parms, const char *pc, const char *, uint32_t off, void *ctx) {
  if (!strcmp(pc, "IntProperty"))
    *(int32_t *)(parms + off) = *(int *)ctx;
}
static void HavocSendTimeToNextWave(uint8_t *gs, int secs) {
  static int s_last = -1;
  if (secs < -1)
    secs = 0;
  if (secs == s_last)
    return;
  bool first = s_last == -1;
  s_last = secs;
  bool ok = CallNamed(gs, L"ClientUpdateTimeToNextWave", FillTimeToNextWave, &secs);
  if (first || secs == -1 || !ok)
    Logf("havoc: next-wave countdown -> %d s%s", secs, ok ? "" : " -- ClientUpdateTimeToNextWave NOT SENT");
}

// Havoc end-of-match rewards list. The client's Havoc end-of-match flow
// (UYEndOfMatchManager::StartEndOfMatchFlow 0x454610 adds the pending step
// "ApplyHavocProgressionData" for game mode 17) runs 0x449470, which waits
// for TWO things, binding a delegate and returning while either is missing:
//   - the PRI match score (+0xA44 != -1): ClientUpdateHighscore, sent at
//     game over (HavocReportRuns);
//   - the game state's reward list (+0x20D0, getter 0x36E940: TArray of 12-byte
//     entries, an "available" bool at +0x20E0, a delegate at +0x20E8) --
//     "PlayerScoreData not yet available. Bind function call to delegate."
// Only AYGameState_Havoc::ClientUpdateRewards (thunk 0x747C30 -> GS vtable
// +0x8A0 -> 0x373E40) fills it and sets "available", and nothing in this exe
// sends it, so the step never completed: the end-of-match scene showed the
// captain and stopped there. Its parameter is TArray<YHavocRewardDataTableRow>
// (0x18 bytes, registration 0x9311F0: m_highscore int +0x08, m_rewardType
// EYHavocRewardType byte +0x0C, m_value int +0x10) -- the DN_HavocRewards_DT
// rows, which the server loaded from m_rewardsDataTableCfgPath
// (DefaultHavoc.ini, an mmogbrain .cfg). 0x373E40 converts m_rewardType 0 and
// 1 only (YHRT_FREEXP, YHRT_CREDITS, the first two names of the enum and the
// only two types the table uses). The screen walks the list in order against
// the weekly best and the match score, so it goes lowest score first.
// The function is an UNRELIABLE multicast (flags 0x84C40, no NetReliable), so
// it is sent at game over and twice more before EndMatch.
// GUESS: when the original server sent it (match start?) is unknown.
static const struct { int32_t highscore; uint8_t type; int32_t value; } kHavocRewardRows[] = {
    // DN_HavocRewards_DT: Beginner, 2, 3, 4, 5, 6, 7 (0 = YHRT_FREEXP, 1 = YHRT_CREDITS)
    {1000, 0, 500}, {1500, 1, 750}, {2500, 1, 1000}, {4500, 0, 2000},
    {8500, 1, 2500}, {15000, 0, 5000}, {25000, 1, 7500},
};
#define HVC_REWARD_ROW_SIZE 0x18
static void FillHavocRewards(uint8_t *parms, const char *pc, const char *, uint32_t off, void *ctx) {
  if (strcmp(pc, "ArrayProperty"))
    return;
  int n = (int)(sizeof kHavocRewardRows / sizeof kHavocRewardRows[0]);
  *(void **)(parms + off) = ctx;
  *(int32_t *)(parms + off + 8) = n;
  *(int32_t *)(parms + off + 12) = n;
}
// Checks the row layout above against reflection once (ArrayProperty Inner
// +0x78 -> StructProperty Struct +0x78 -> fields, as the team-info struct
// was found); false = do not send.
static bool HavocRewardRowLayoutOK(uint8_t *gs) {
  static int s_ok = -1;
  if (s_ok >= 0)
    return s_ok == 1;
  s_ok = 0;
  FNameMin n = {};
  ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&n, L"ClientUpdateRewards", 1);
  void *fn = ((tFindFunctionChecked)(g_base + RVA_FIND_FUNCTION_CHECKED))(gs, *(uint64_t *)&n);
  UObjectMin *arr = fn && IsReadable((uint8_t *)fn + 0x40, 8) ? *(UObjectMin **)((uint8_t *)fn + 0x38) : nullptr;
  UObjectMin *inner = arr && IsReadable((uint8_t *)arr + 0x80, 8) ? *(UObjectMin **)((uint8_t *)arr + 0x78) : nullptr;
  UObjectMin *st = inner && IsReadable((uint8_t *)inner + 0x80, 8) ? *(UObjectMin **)((uint8_t *)inner + 0x78) : nullptr;
  int hs = -1, ty = -1, va = -1;
  if (st && IsReadable(st, 0x40) && !strcmp(ClassNameOf(st), "ScriptStruct"))
    for (UObjectMin *f = *(UObjectMin **)((uint8_t *)st + 0x38); f && IsReadable(f, 0x58); f = *(UObjectMin **)((uint8_t *)f + 0x28)) {
      const char *fnm = NameText(f->Name);
      int off = (int)*(uint32_t *)((uint8_t *)f + 0x50);
      if (fnm && !strcmp(fnm, "m_highscore")) hs = off;
      else if (fnm && !strcmp(fnm, "m_rewardType")) ty = off;
      else if (fnm && !strcmp(fnm, "m_value")) va = off;
    }
  s_ok = hs == 0x08 && ty == 0x0C && va == 0x10 && inner && IsReadable((uint8_t *)inner + 0x34, 4) &&
         *(int32_t *)((uint8_t *)inner + 0x34) == HVC_REWARD_ROW_SIZE;
  Logf("havoc: YHavocRewardDataTableRow by reflection (%s %s, %s): element size %d, m_highscore +0x%X, "
       "m_rewardType +0x%X, m_value +0x%X -> %s", arr ? ClassNameOf(arr) : "?", arr ? NameText(arr->Name) : "?",
       st ? NameText(st->Name) : "?", inner && IsReadable((uint8_t *)inner + 0x34, 4) ? *(int32_t *)((uint8_t *)inner + 0x34) : -1,
       hs, ty, va, s_ok ? "OK" : "MISMATCH, not sent");
  return s_ok == 1;
}

static void HavocSendRewards(uint8_t *gs, const char *why) {
  if (!HavocRewardRowLayoutOK(gs))
    return;
  static uint8_t s_rows[sizeof kHavocRewardRows / sizeof kHavocRewardRows[0]][HVC_REWARD_ROW_SIZE];
  for (size_t i = 0; i < sizeof kHavocRewardRows / sizeof kHavocRewardRows[0]; ++i) {
    memset(s_rows[i], 0, HVC_REWARD_ROW_SIZE);
    *(int32_t *)(s_rows[i] + 0x08) = kHavocRewardRows[i].highscore;
    s_rows[i][0x0C] = kHavocRewardRows[i].type;
    *(int32_t *)(s_rows[i] + 0x10) = kHavocRewardRows[i].value;
  }
  bool ok = CallNamed(gs, L"ClientUpdateRewards", FillHavocRewards, s_rows);
  uint8_t *avail = gs + 0x20E0;
  Logf("havoc: reward list (%d DN_HavocRewards_DT rows) -> clients (%s)%s; host copy available %d",
       (int)(sizeof kHavocRewardRows / sizeof kHavocRewardRows[0]), why, ok ? "" : " -- ClientUpdateRewards NOT SENT",
       IsReadable(avail, 1) ? *avail : -1);
}

// Clears every connected player's ready flag (a new wave, a new choice).
static void HavocClearReady(uint8_t *gs) {
  uint8_t *pcs[16];
  int n = HavocHumanPCs(gs, pcs, 16);
  for (int i = 0; i < n; ++i)
    HavocSetReadyFlag(pcs[i], false);
  InterlockedExchange(&g_hvcReadyCount, 0);
}

// One-time check of every reflected offset the director uses against the
// engine's own reflection (PropOffset: UProperty Offset_Internal). The native
// ones were also read off their property registration in the exe
// (2026-10-19); the Blueprint ones (GameState_Havoc_BP, PVE_HordeManager_BP)
// exist only in the cooked assets, so this is their only check. A MISMATCH
// means the constant is wrong for this build: the director writes there.
static void HavocCheckOffsets(uint8_t *gm, uint8_t *gs) {
  struct Want { int which; const char *name; int off; };
  static const Want kWant[] = {
      {0, "m_waveCompleteDuration", OFF_HVC_GM_WAVE_COMPLETE_DUR}, {0, "m_upgradeSelectionDuration", OFF_HVC_GM_UPGRADE_DUR},
      {0, "m_waveStartDelayDuration", OFF_HVC_GM_WAVE_START_DELAY}, {0, "m_pveEventManager", OFF_HVC_GM_PVE_EVENT_MANAGER},
      {0, "OnPVEModeStarted", OFF_HVC_GM_ON_PVE_MODE_STARTED}, {0, "OnAnyNPCKilled", OFF_HVC_GM_ON_ANY_NPC_KILLED},
      {1, "m_isMatchStarted", OFF_HVC_GS_IS_MATCH_STARTED}, {1, "m_numAliveEnemies", OFF_HVC_GS_NUM_ALIVE},
      {1, "m_numEnemiesKilledThisWave", OFF_HVC_GS_KILLED}, {1, "m_maxWaveEnemies", OFF_HVC_GS_MAX_WAVE_ENEMIES},
      {1, "m_maxNumberOfWaves", OFF_HVC_GS_MAX_WAVES}, {1, "m_currentWaveIndex", OFF_HVC_GS_WAVE_INDEX},
      {1, "m_currentWaveState", OFF_HVC_GS_WAVE_STATE}, {1, "m_currentWaveDuration", OFF_HVC_GS_WAVE_DURATION},
      {1, "m_currentHavocState", OFF_HVC_GS_HAVOC_STATE}, {1, "m_wavesReached", OFF_HVC_GS_WAVES_REACHED},
      {1, "m_playerWaveXP", OFF_HVC_GS_PLAYER_WAVE_XP}, {1, "m_totalXP", OFF_HVC_GS_TOTAL_XP},
      {1, "m_pveEventManager", OFF_HVC_GS_PVE_EVENT_MANAGER}, {1, "OnHordeWaveStateChanged", OFF_HVC_GS_ON_WAVE_STATE_CHANGED},
      {1, "EventStarted", OFF_HVC_GS_EVENT_STARTED}, {1, "HordeManager", OFF_HVC_GS_HORDE_MANAGER},
      {2, "GameMode", OFF_HVC_HM_GAME_MODE}, {2, "Waves", OFF_HVC_HM_WAVES},
      {2, "m_combatSceneManager", OFF_PVE_EM_COMBAT_SCENE_MANAGER},
  };
  int hmOff = PropOffset((UObjectMin *)gs, "HordeManager");
  uint8_t *hm = hmOff > 0 && IsReadable(gs + hmOff, 8) ? *(uint8_t **)(gs + hmOff) : nullptr;
  uint8_t *objs[3] = {gm, gs, hm};
  int ok = 0, bad = 0, missing = 0;
  for (const Want &w : kWant) {
    uint8_t *o = objs[w.which];
    int got = o ? PropOffset((UObjectMin *)o, w.name) : -2;
    if (got == w.off)
      ++ok;
    else if (got < 0) {
      ++missing;
      Logf("havoc: offsets: %s.%s not reflected%s (constant 0x%X unchecked)", o ? ClassNameOf(o) : "?", w.name,
           o ? "" : " -- object missing", w.off);
    } else {
      ++bad;
      Logf("havoc: offsets: MISMATCH %s.%s is +0x%X, constant +0x%X", ClassNameOf(o), w.name, got, w.off);
    }
  }
  Logf("havoc: offsets checked against reflection: %d OK, %d MISMATCH, %d not reflected", ok, bad, missing);
}

// One-time dump of the game mode's / game state's own Havoc rule settings
// (reflected names from the class registrations; values are the BP defaults
// of GameMode_Havoc_BP / GameState_Havoc_BP plus DefaultHavoc.ini). The
// director should follow these rather than its own guesses.
static void HavocLogRules(uint8_t *gm, uint8_t *gs) {
  static const char *const kGm[] = {"m_firstWaveDelay", "m_automaticallyStartFirstWave", "m_waveStartDelayDuration",
                                    "m_waveStartDuration", "m_waveEndDuration", "m_waveCompleteDuration",
                                    "m_upgradeSelectionDuration", "m_monsterKillXP", "m_waveScoreXPMultiplier",
                                    "m_killFighterJetsOnWaveEnd", "m_refillPlayerTeamRespawnsAfterWave",
                                    "m_respawnsToRefill", "m_forceRespawnInWave", "m_respawningWaveTime",
                                    "m_respawningWaveGracePeriodTime", "m_canPlayersRespawnAsCapitalShipsAfterWave",
                                    "m_maxPlayersPerTeam", "m_maxPlayerTeamRespawns"};
  static const char *const kGs[] = {"m_maxNumberOfWaves", "m_maxWaveEnemies", "m_waveRespawningTime",
                                    "m_allowCancelWaveSpawning", "m_useWaveSpawning", "m_endOfMatchDuration",
                                    "m_maxModifiers", "m_pveDifficulty", "m_playerTeamRespawnsLeft"};
  for (int pass = 0; pass < 2; ++pass) {
    uint8_t *o = pass ? gs : gm;
    const char *const *names = pass ? kGs : kGm;
    int n = pass ? (int)(sizeof kGs / sizeof *kGs) : (int)(sizeof kGm / sizeof *kGm);
    for (int i = 0; i < n; ++i) {
      int off = PropOffset((UObjectMin *)o, names[i]);
      if (off < 0 || !IsReadable(o + off, 4)) {
        Logf("havoc: rule %s.%s not reflected", ClassNameOf(o), names[i]);
        continue;
      }
      Logf("havoc: rule %s.%s +0x%X = int %d / float %g / byte %u", ClassNameOf(o), names[i], off,
           *(int32_t *)(o + off), *(float *)(o + off), o[off]);
    }
  }
}

// Smoke only: the waves the run plays, DN_HOST_HAVOC_SMOKE_WAVES="first-last"
// (e.g. 7-16 for the boss waves and the long ones); 4-4 without it. The run
// ends after that many cleared waves, so "21-23" also covers the loop back to
// wave 13.
static void HavocSmokeWaves(int *first, int *count) {
  int a = 4, b = 4;
  char buf[24];
  DWORD n = GetEnvironmentVariableA("DN_HOST_HAVOC_SMOKE_WAVES", buf, sizeof buf);
  if (!(n > 0 && n < sizeof buf && sscanf_s(buf, "%d-%d", &a, &b) == 2 && a >= 1 && a <= 22 && b >= a && b <= 60))
    a = b = 4;
  *first = a, *count = b - a + 1;
}

// Smoke only: one living listed enemy is destroyed (no killer, no score).
static void HavocSmokeKill() {
  uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
  uint8_t *arr = scene ? *(uint8_t **)(scene + OFF_SCENE_NPCS) : nullptr;
  int cnt = scene ? *(int32_t *)(scene + OFF_SCENE_NPCS_COUNT) : 0;
  for (LONG i = 0; arr && i < g_hvcEnemyCount && i < 256; ++i) {
    int id = (int)g_hvcEnemyIds[i];
    if (id < 0 || id >= cnt || !arr[(size_t)id * NPC_SPAWN_SIZE + OFF_NPCSPAWN_INSTANCED])
      continue;
    void *pawn = ((tWeakGet)(g_base + RVA_WEAK_PTR_GET))(arr + (size_t)id * NPC_SPAWN_SIZE + OFF_NPCSPAWN_PAWN);
    if (!pawn)
      continue;
    Logf("havoc: SMOKE -- destroying enemy %d %s %p (max health %.0f)", id, ClassNameOf(pawn), pawn, HavocMaxHealth(pawn));
    ((uint8_t(__fastcall *)(void *, uint8_t, uint8_t))(g_base + 0x1716740))(pawn, 0, 1); // AActor::Destroy
    return;
  }
}

// The wave time bonus of the game's own table PvEWaveScoring_Havoc
// (YWaveScoringData): m_maxBonus 500, m_pointsLostPerSecond 15 and, by wave,
// m_timeLimitA (300 s from wave 8 on). Nothing left in this exe reads it.
// Paid as team XP, the run's score, since 2026-12-23 (operator).
// GUESS: the rule (the full bonus up to m_timeLimitA, then 15 less per second;
// m_timeLimitB, 2000 s in every row, is not used), that it counted into the
// score, and that the clock stops at the last enemy, not at the last XP drop.
static int HavocWaveTimeBonus(int wave, int secs) {
  static const int kLimitA[] = {80, 100, 120, 160, 200, 240, 280, 300};
  int row = wave < 1 ? 0 : wave > 8 ? 7 : wave - 1;
  int over = secs - kLimitA[row];
  return over <= 0 ? 500 : HvcMax(0, 500 - 15 * over);
}

static void HavocDirectorTick(uint8_t *gm) {
  static void *s_for = nullptr;
  static int s_on = 0, s_phase = -1, s_wave = 0, s_secs = 0, s_waitStart = 0, s_peakAlive = 0;
  static int s_smokeCleared = 0; // waves cleared, for the smoke run's end
  if (s_for != gm) {
    s_for = gm;
    s_on = ClassChainContains((UObjectMin *)gm, "YGameMode_Havoc");
    s_phase = -1, s_wave = 0, s_secs = 0, s_waitStart = 0, s_peakAlive = 0, s_smokeCleared = 0;
    if (s_on)
      Logf("havoc: director on for %p (start delay %d s, complete %.0f s, upgrade %d s)", gm,
           *(int32_t *)(gm + OFF_HVC_GM_WAVE_START_DELAY), *(float *)(gm + OFF_HVC_GM_WAVE_COMPLETE_DUR),
           *(int32_t *)(gm + OFF_HVC_GM_UPGRADE_DUR));
  }
  if (!s_on || !IsReadable(gm + OFF_GM_GAMESTATE, 8))
    return;
  uint8_t *gs = *(uint8_t **)(gm + OFF_GM_GAMESTATE);
  if (!IsReadable(gs, OFF_HVC_GS_HORDE_MANAGER + 8) || !ClassChainContains((UObjectMin *)gs, "YGameState_Havoc"))
    return;
  static void *s_checked = nullptr;
  if (s_checked != gs) {
    s_checked = gs;
    HavocCheckOffsets(gm, gs);
    HavocLogRules(gm, gs);
    {
      void **vt = *(void ***)gm;
      Logf("havoc: game mode vtable +0x870 (SpawnPlayer's spawn gate) -> RVA 0x%llX",
           (unsigned long long)((uintptr_t)vt[0x870 / 8] - g_base));
    }
  }
  uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
  auto enterState = (void (*)(uint8_t *, uint8_t))(base + RVA_HVC_ENTER_NEW_STATE);
  auto waveChanged = (void (*)(uint8_t *))(base + RVA_HORDE_WAVE_STATE_CHANGED);
  {
    int listed = HavocCountAliveEnemies(gm, gs);
    if (listed >= 0)
      *(int32_t *)(gs + OFF_HVC_GS_NUM_ALIVE) = listed;
  }
  int alive = *(int32_t *)(gs + OFF_HVC_GS_NUM_ALIVE);
  auto go = [&](int havoc, int horde) {
    s_phase = havoc, s_secs = 0;
    gs[OFF_HVC_GS_HAVOC_STATE] = (uint8_t)havoc;
    if (horde >= 0) {
      *(int32_t *)(gs + OFF_HVC_GS_WAVE_INDEX) = s_wave;
      gs[OFF_HVC_GS_WAVE_STATE] = (uint8_t)horde;
      waveChanged(gs);
      // The horde manager's YHordeEventManager::OnWaveStateChanged is a
      // native-called event; its caller went with the server code.
      CallWaveEvent(*(void **)(gs + OFF_HVC_GS_HORDE_MANAGER), L"OnWaveStateChanged", horde, s_wave);
    }
    enterState(gs, (uint8_t)havoc);
    void *hmGm = IsReadable(*(uint8_t **)(gs + OFF_HVC_GS_HORDE_MANAGER), OFF_HVC_HM_GAME_MODE + 8)
                     ? *(void **)(*(uint8_t **)(gs + OFF_HVC_GS_HORDE_MANAGER) + OFF_HVC_HM_GAME_MODE) : nullptr;
    Logf("havoc: wave %d -> havoc state %d, horde wave state %d (alive %d, killed %d, max %d, EventStarted %d, "
         "hm.GameMode %p)", s_wave, havoc, horde, *(int32_t *)(gs + OFF_HVC_GS_NUM_ALIVE), *(int32_t *)(gs + OFF_HVC_GS_KILLED),
         *(int32_t *)(gs + OFF_HVC_GS_MAX_WAVE_ENEMIES), gs[OFF_HVC_GS_EVENT_STARTED], hmGm);
  };
  ++s_secs;
  HavocApplyBoosts();
  HavocApplyModifiers();
  // Game over: the run is reported, the clients get their scores, and the
  // match ends 6 s later (GameState_Havoc_BP's outro is 4 s).
  if (s_phase == 4) {
    if (s_secs == 2 || s_secs == 4)
      HavocSendRewards(gs, "game over, resend");
    if (s_secs == 6) {
      int win = g_hvcBpEnd == 1;
      gs[OFF_GS_WINNING_TEAM] = (uint8_t)(win ? 1 : 2);
      Logf("havoc: ending the match (%s, wave %d, waves reached %d, team XP %d)", win ? "won" : "lost", s_wave,
           *(int32_t *)(gs + OFF_HVC_GS_WAVES_REACHED), *(int32_t *)(gs + OFF_HVC_GS_TOTAL_XP));
      void **vt = *(void ***)gm;
      ((void(__fastcall *)(void *))vt[VT_GM_END_MATCH / 8])(gm);
    }
    return;
  }
  auto gameOver = [&](const char *why) {
    Logf("havoc: GAME OVER at wave %d (%s)", s_wave, why);
    HavocSendTimeToNextWave(gs, -1);
    HavocEndWaveModifiers();
    for (auto &e : g_hvcEliminated)
      e = nullptr;
    s_phase = 4, s_secs = 0;
    gs[OFF_HVC_GS_HAVOC_STATE] = 4;
    enterState(gs, 4);
    HavocReportRuns(gs);
    HavocSendRewards(gs, "game over");
  };
  static int s_smokeEnd = -1;
  if (s_smokeEnd < 0)
    s_smokeEnd = SwitchOn("DN_HOST_HAVOC_SMOKE", "dn_host_havoc_smoke.txt") ? 1 : 0;
  if (s_smokeEnd && s_phase == 2 && s_secs % 2 == 0 && s_secs >= 10)
    HavocSmokeKill();
  int smokeFirst = 4, smokeCount = 1;
  if (s_smokeEnd)
    HavocSmokeWaves(&smokeFirst, &smokeCount);
  if (s_smokeEnd && s_phase == 0 && s_secs >= 5 && s_smokeCleared >= smokeCount) {
    HavocVerifyShipClasses();
    gameOver("smoke test switch: its last wave is cleared");
    return;
  }
  if (s_phase >= 0 && g_hvcBpEnd) {
    gameOver(g_hvcBpEnd == 1 ? "the horde manager called PlayersWin" : "the BP called PlayersLose");
    return;
  }
  // Lost: no connected player has a living ship for 3 s during a wave.
  static int s_downSecs = 0;
  if (s_phase == 2)
    HavocTrackEliminations(gs);
  if (s_phase >= 0) {
    HavocSendTeamInfo(gs, false);
    HavocSendWaveProgress(gs, s_phase);
  }
  if (s_phase == 1 || s_phase == 2) {
    int humans = 0, up = HavocPlayersAlive(gs, &humans);
    s_downSecs = up == 0 ? s_downSecs + 1 : 0;
    if (s_downSecs == 1)
      Logf("havoc: no living player ship (%d connected) -- game over in 3 s unless one comes back", humans);
    if (s_downSecs >= 3) {
      s_downSecs = 0;
      gameOver("every player's ship was destroyed during the wave");
      return;
    }
  } else
    s_downSecs = 0;
  if (s_phase < 0) {
    // Wave 1 starts m_firstWaveDelay after the match starts: the game mode's
    // own value, 18 s in GameMode_Havoc_BP (read 2026-10-19 by reflection;
    // the PR waited a guessed 20 s). GUESS: the trigger. The BP also has
    // m_automaticallyStartFirstWave = false, so the original server may have
    // waited for something else (a ready-up?) before counting.
    // Test switch for a headless host with no player (dn_host_havoc_smoke.txt):
    // start without m_isMatchStarted at wave 4 (or DN_HOST_HAVOC_SMOKE_WAVES), destroy an enemy every 2 s
    // and force game over after the wave --
    // exercises modifiers, enemy boosts, the multicast and EndMatch. Use with
    // dn_host_havoc_fast_waves.txt.
    static int s_smoke = -1;
    if (s_smoke < 0) {
      s_smoke = SwitchOn("DN_HOST_HAVOC_SMOKE", "dn_host_havoc_smoke.txt") ? 1 : 0;
      for (uint8_t ev = SCORING_EVENT_HAVOC_KILL; ev <= SCORING_EVENT_HAVOC_BOSS_PICKUP; ++ev) {
        int32_t score = -1;
        bool have = HavocScoreEvent(gm, nullptr, ev, &score);
        Logf("havoc: scoring row %d %s, score %d", ev, have ? "loaded" : "NOT LOADED", score);
      }
    }
    if (!gs[OFF_HVC_GS_IS_MATCH_STARTED] && !s_smoke)
      return;
    if (++s_waitStart == 1) {
      UObjectMin *hm = *(UObjectMin **)(gs + OFF_HVC_GS_HORDE_MANAGER);
      UObjectMin *em = IsReadable(gm + OFF_HVC_GM_PVE_EVENT_MANAGER, 8) ? *(UObjectMin **)(gm + OFF_HVC_GM_PVE_EVENT_MANAGER) : nullptr;
      Logf("havoc: match started; HordeManager %p %s, event manager %p %s", hm, ClassNameOf(hm), em, ClassNameOf(em));
      // The PvE start the server build would have run: register the map's
      // horde manager as the event manager, then OnPVEModeStarted. GameState
      // _Havoc_BP's EventStarted and the manager's wave spawning hang off it.
      Logf("havoc: before start: hm.GameMode %p, hm.Waves %d, bound OnPVEModeStarted %d, "
           "OnHordeWaveStateChanged %d", IsReadable(hm, OFF_HVC_HM_GAME_MODE + 8) ? *(void **)((uint8_t *)hm + OFF_HVC_HM_GAME_MODE) : nullptr,
           DelegateBound((uint8_t *)hm + OFF_HVC_HM_WAVES), DelegateBound(gm + OFF_HVC_GM_ON_PVE_MODE_STARTED),
           DelegateBound(gs + OFF_HVC_GS_ON_WAVE_STATE_CHANGED));
      if (hm && ClassChainContains(hm, "YPVEEventManager")) {
        void **csm = (void **)((uint8_t *)hm + OFF_PVE_EM_COMBAT_SCENE_MANAGER);
        void *scene = ((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
        Logf("havoc: hm.m_combatSceneManager %p, world scene manager %p %s", *csm, scene,
             scene ? ClassNameOf((UObjectMin *)scene) : "");
        if (!*csm && scene)
          *csm = scene;
        // PvE difficulty. PVE_EnemyGroupSpawn_Component picks the enemy name by
        // YGameState_PVE::GetPVEDifficulty (1 Recruit / 2 Veteran / 3 Legendary);
        // 0 has no case, so PawnIdToSpawn stays None and the group stalls with
        // GroupSpawnInProgress set (m_pveDifficulty is 0 on the host). First the manager's own native InitializePVEDifficulty (real
        // code, 0x75D7A0 -> vtable +0x108); if that leaves 0, the manager's
        // m_previewDifficulty -- the map's own value, 1 on HVC_Map1.
        // GUESS: the server build's source of the lobby-chosen difficulty is unknown.
        int dOff = PropOffset((UObjectMin *)gs, "m_pveDifficulty");
        int pOff = PropOffset(hm, "m_previewDifficulty");
        if (dOff > 0 && !gs[dOff]) {
          bool called = CallNoParms(hm, L"InitializePVEDifficulty");
          int after = gs[dOff];
          if (!gs[dOff] && pOff > 0 && ((uint8_t *)hm)[pOff])
            gs[dOff] = ((uint8_t *)hm)[pOff];
          Logf("havoc: pve difficulty: InitializePVEDifficulty called %d -> %d; now %d (preview %d)", called, after,
               gs[dOff], pOff > 0 ? ((uint8_t *)hm)[pOff] : -1);
        }
        // Start the combat scene manager. Its tick (0x2693A0) spawns entries only
        // while +0x444 is 0; BeginPlay (0x23B83D) sets it to 1 when the net mode
        // is 1, and only AYAICombatSceneManager::StartCombat (0x2681A0) clears it
        // -- it also schedules each queued entry's spawn time (+0x00 = world time
        // + the summed +0x80 delays). The game calls it only from the game mode's
        // team fill (0x381FA0, at 0x3822C6, notify=false), which Havoc never
        // runs, so AddNPCSpawnByDataset entries (time 0, pawn class resolved by
        // the tick from the dataset id at +0x18 via 0x24FD00) sat unspawned.
        // GUESS: where the server build started combat in PvE is unknown; this
        // makes the same call the game makes, once, at PvE start.
        if (scene && IsReadable((uint8_t *)scene + OFF_SCENE_COMBAT_NOT_STARTED, 1)) {
          uint8_t before = ((uint8_t *)scene)[OFF_SCENE_COMBAT_NOT_STARTED];
          int queued = *(int32_t *)((uint8_t *)scene + OFF_SCENE_NPCS_COUNT);
          if (before)
            ((tSceneStartCombat)(g_base + RVA_SCENE_START_COMBAT))(scene, 0);
          Logf("havoc: scene manager StartCombat: not-started flag %u -> %u (%d entries queued)", before,
               ((uint8_t *)scene)[OFF_SCENE_COMBAT_NOT_STARTED], queued);
        }
        if (!em)
          *(UObjectMin **)(gm + OFF_HVC_GM_PVE_EVENT_MANAGER) = hm;
        if (!*(void **)(gs + OFF_HVC_GS_PVE_EVENT_MANAGER))
          *(UObjectMin **)(gs + OFF_HVC_GS_PVE_EVENT_MANAGER) = hm;
        if (DelegateBound(gm + OFF_HVC_GM_ON_PVE_MODE_STARTED) > 0) {
          ((void (*)(void *, void *))(base + RVA_MULTICAST_BROADCAST_NOPARMS))(gm + OFF_HVC_GM_ON_PVE_MODE_STARTED, nullptr);
          Logf("havoc: OnPVEModeStarted broadcast");
        } else {
          bool a = CallNoParms(hm, L"OnPVEModeStarted");
          bool b = CallNoParms(gs, L"OnPVEModeStarted_Event");
          Logf("havoc: OnPVEModeStarted unbound -- called directly: manager %d, game state %d", a, b);
        }
        Logf("havoc: after start: EventStarted %d, bound OnHordeWaveStateChanged %d, hm.Waves %d",
             gs[OFF_HVC_GS_EVENT_STARTED], DelegateBound(gs + OFF_HVC_GS_ON_WAVE_STATE_CHANGED),
             DelegateBound((uint8_t *)hm + OFF_HVC_HM_WAVES));
      }
    }
    static int s_firstDelay = -1;
    if (s_firstDelay < 0) {
      int off = PropOffset((UObjectMin *)gm, "m_firstWaveDelay");
      float f = off > 0 && IsReadable(gm + off, 4) ? *(float *)(gm + off) : -1.0f;
      s_firstDelay = f >= 1.0f && f <= 300.0f ? (int)(f + 0.5f) : 20;
      Logf("havoc: first wave %d s after the match start (m_firstWaveDelay %g)", s_firstDelay, f);
    }
    if (s_waitStart < s_firstDelay) {
      HavocSendTimeToNextWave(gs, s_firstDelay - s_waitStart);
      return;
    }
    // The smoke run starts at wave 4, the first one with reinforcements,
    // unless DN_HOST_HAVOC_SMOKE_WAVES says otherwise.
    int first = 4, count = 1;
    HavocSmokeWaves(&first, &count);
    s_wave = s_smoke ? first : 1;
    HavocStartWaveModifiers(gs, s_wave);
    go(1, 1);
    return;
  }
  if (alive > s_peakAlive)
    s_peakAlive = alive;
  if (s_secs % 10 == 0)
    Logf("havoc: wave %d state %d t+%d s: alive %d (peak %d), killed %d, max %d", s_wave, s_phase, s_secs, alive,
         s_peakAlive, *(int32_t *)(gs + OFF_HVC_GS_KILLED), *(int32_t *)(gs + OFF_HVC_GS_MAX_WAVE_ENEMIES));
  switch (s_phase) {
  case 1: // WaveStarting
    if (s_secs >= HvcMax(3, *(int32_t *)(gm + OFF_HVC_GM_WAVE_START_DELAY))) {
      s_peakAlive = 0;
      *(int32_t *)(gs + OFF_HVC_GS_KILLED) = 0;
      *(int32_t *)(gs + OFF_HVC_GS_PLAYER_WAVE_XP) = 0;
      InterlockedExchange(&g_hvcWaveConditions, 0);
      go(2, 2);
    }
    break;
  case 2: { // WaveInProgress
    // GUESS: 15 s grace for the spawn-in; 120 s with nothing alive = nothing spawns.
    // Test switch for unattended runs (nobody kills the enemies): the wave
    // ends after 40 s with the 750 XP GameMode_Havoc_BP grants at a clear.
    static int s_fastWaves = -1;
    if (s_fastWaves < 0)
      s_fastWaves = SwitchOn("DN_HOST_HAVOC_FAST_WAVES", "dn_host_havoc_fast_waves.txt") ? 1 : 0;
    bool fastEnd = s_fastWaves && s_secs >= 40;
    if (fastEnd) {
      Logf("havoc: fast-waves test switch: ending wave %d with %d alive", s_wave, alive);
      HavocAddXP(gm, 750, "fast-waves test switch");
    }
    // Over when GameState_Havoc_BP says so: SetSpecialWaveConditionsFulfilled
    // (true) after its CheckWaveOver -- enemies dead and every XP drop picked
    // up or expired (HookBoolParmExecThunk). GUESS fallbacks: 60 s after the
    // last listed enemy died (a drop lives 40 s), or 120 s with nothing
    // spawned. m_wavesReached is NOT written here: IncrementWavesReached is
    // real code, called by the BP's OnEnterWaveStartingState.
    static int s_clearSecs = 0;
    s_clearSecs = s_peakAlive > 0 && alive == 0 ? s_clearSecs + 1 : 0;
    bool bpOver = g_hvcWaveConditions != 0;
    if (fastEnd || bpOver || s_clearSecs >= 60 || (s_peakAlive == 0 && s_secs >= 120)) {
      Logf("havoc: wave %d over after %d s (%s)", s_wave, s_secs,
           fastEnd ? "fast-waves test switch" : bpOver ? "BP: SetSpecialWaveConditionsFulfilled"
           : s_peakAlive ? "fallback: 60 s after the last kill" : "fallback: nothing spawned");
      if (!fastEnd && s_peakAlive > 0) {
        int fought = HvcMax(0, s_secs - s_clearSecs), bonus = HavocWaveTimeBonus(s_wave, fought);
        Logf("havoc: wave %d time bonus %d (last enemy gone after %d s)", s_wave, bonus, fought);
        HavocAddXP(gm, bonus, "wave time bonus");
      }
      s_clearSecs = 0;
      *(int32_t *)(gs + OFF_HVC_GS_WAVE_DURATION) = s_secs;
      HavocEndWaveModifiers();
      HavocReleaseEliminated();
      ++s_smokeCleared;
      go(3, 3);
    }
    break;
  }
  case 3: // WaveComplete
    if (s_secs >= HvcMax(3, (int)*(float *)(gm + OFF_HVC_GM_WAVE_COMPLETE_DUR))) {
      HavocClearReady(gs);
      go(0, -1);
      HavocOfferUpgrades(gs);
    }
    break;
  case 0: { // UpgradeSelection
    int ready = 0, humans = HavocHumanCount(gs, &ready);
    bool allReady = humans > 0 && ready >= humans && s_secs >= 3;
    if (allReady)
      Logf("havoc: all %d human(s) ready after %d s -- starting wave %d", humans, s_secs, s_wave + 1);
    if (allReady || s_secs >= HvcMax(5, *(int32_t *)(gm + OFF_HVC_GM_UPGRADE_DUR))) {
      // The next wave follows the game state's index: at the last wave of
      // Waves, PVE_HordeManager_BP sets it back to WaveToLoopBackTo - 1
      // (AYGameState_Havoc::SetWaveIndex, real code) and the run loops.
      int gsWave = *(int32_t *)(gs + OFF_HVC_GS_WAVE_INDEX);
      if (gsWave != s_wave)
        Logf("havoc: the horde manager moved the wave index %d -> %d (loop)", s_wave, gsWave);
      s_wave = gsWave + 1;
      HavocStartWaveModifiers(gs, s_wave);
      HavocClearReady(gs);
      go(1, 1);
    }
    break;
  }
  }
  // The countdown to the next WaveStarting: WaveComplete + UpgradeSelection;
  // -1 (hidden) otherwise.
  int upgradeSecs = HvcMax(5, *(int32_t *)(gm + OFF_HVC_GM_UPGRADE_DUR));
  int completeSecs = HvcMax(3, (int)*(float *)(gm + OFF_HVC_GM_WAVE_COMPLETE_DUR));
  HavocSendTimeToNextWave(gs, s_phase == 0 ? upgradeSecs - s_secs
                              : s_phase == 3 ? completeSecs - s_secs + upgradeSecs : -1);
}

#define RVA_GET_RAND_SPAWN_FOR_NPC 0x371B50 // AYGameMode_Multiplayer::GetRandSpawnForNPC(gm, npc index) -> spawn id index
#define RVA_SPAWN_ID_CLASS 0x2D2930         // (dataset, FName) -> EYShipClass byte
#define RVA_SPAWN_ID_TIER 0x2D2D50          // (dataset, FName) -> tier
typedef uint32_t(__fastcall *tGetRandSpawnForNpc)(void *gm, int npc);
typedef uint8_t(__fastcall *tSpawnIdClass)(void *dataset, uint64_t id);
typedef int64_t(__fastcall *tSpawnIdTier)(void *dataset, uint64_t id);
static tGetRandSpawnForNpc g_origGetRandSpawnForNpc = nullptr;

// Turbo TDM: the tier a bot's ship should have, AYGameMode_Multiplayer::
// GetAISpawnTier (0x36D890, .pdata 0x36D890-0x36DB3A, called only by
// GetRandSpawnForNPC). It answers tier 1-2, 2-3 or 4-5 by fleet and score, but
// a Turbo bot list entry holds ONE tier per fleet (2, 3 or 5). For the missing
// tier the game logs "No ship of intended tier" and picks any ship of the
// entry, past the two-per-class limit: 443 of 3292 picks, all of them in that
// fallback (audit 2026-12-22). So the answer becomes the nearest tier the
// entry has.
#define RVA_GET_AI_SPAWN_TIER 0x36D890
typedef int(__fastcall *tGetAiSpawnTier)(void *gm, int team);
static tGetAiSpawnTier g_origGetAiSpawnTier = nullptr;
static uint32_t g_entryTiers = 0; // bit per tier, set while GetRandSpawnForNPC runs
static int __fastcall HookGetAiSpawnTier(void *gm, int team) {
  int tier = g_origGetAiSpawnTier(gm, team);
  uint32_t have = g_entryTiers;
  if (!have || tier < 0 || tier > 10 || (have >> tier & 1))
    return tier;
  for (int d = 1; d <= 10; ++d)
    for (int s = 1; s >= -1; s -= 2) {
      int t = tier + s * d;
      if (t < 0 || t > 10 || !(have >> t & 1))
        continue;
      static int s_logged = 0;
      if (s_logged++ < 20)
        Logf("turbo bots: tier %d asked, the bot's list has none -> tier %d", tier, t);
      return t;
    }
  return tier;
}
static uint32_t SpawnEntryTiers(uint8_t *gm, int npc) {
  uint32_t have = 0;
  __try {
    int n = *(int32_t *)(gm + OFF_GM_NPC_COUNT);
    uint8_t *list = *(uint8_t **)(gm + OFF_GM_NPC_LIST);
    if (npc < 0 || npc >= n || !IsReadable(list, (size_t)n * NPC_ENTRY_SIZE))
      return 0;
    uint8_t *e = list + (size_t)npc * NPC_ENTRY_SIZE;
    uint64_t *ids = *(uint64_t **)(e + 0x10);
    int nid = *(int32_t *)(e + 0x18);
    uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
    void *dataset = scene && IsReadable(scene + 0x3D0, 8) ? *(void **)(scene + 0x3D0) : nullptr;
    if (!ids || nid <= 0 || !dataset || !IsReadable(ids, (size_t)nid * 8))
      return 0;
    for (int j = 0; j < nid; ++j) {
      int64_t t = ((tSpawnIdTier)(g_base + RVA_SPAWN_ID_TIER))(dataset, ids[j]);
      if (t >= 0 && t <= 10)
        have |= 1u << t;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
  return have;
}

static uint32_t __fastcall HookGetRandSpawnForNpc(void *gameMode, int npc) {
  g_entryTiers = g_origGetAiSpawnTier ? SpawnEntryTiers((uint8_t *)gameMode, npc) : 0;
  uint32_t pick = g_origGetRandSpawnForNpc(gameMode, npc);
  g_entryTiers = 0;
  __try {
    uint8_t *gm = (uint8_t *)gameMode;
    if (g_botClassGm != gm) {
      memset(g_botClass, -1, sizeof g_botClass);
      g_botClassGm = gm;
    }
    int n = *(int32_t *)(gm + OFF_GM_NPC_COUNT);
    uint8_t *list = *(uint8_t **)(gm + OFF_GM_NPC_LIST);
    if (pick == 0xFFFFFFFFu || npc < 0 || npc >= n || npc >= 512 || !IsReadable(list, (size_t)n * NPC_ENTRY_SIZE))
      return pick;
    uint8_t *e = list + (size_t)npc * NPC_ENTRY_SIZE;
    int team = e[8];
    uint64_t *ids = *(uint64_t **)(e + 0x10);
    int nid = *(int32_t *)(e + 0x18);
    uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
    void *dataset = scene && IsReadable(scene + 0x3D0, 8) ? *(void **)(scene + 0x3D0) : nullptr;
    if ((team != 1 && team != 2) || !ids || (int)pick >= nid || !dataset || !IsReadable(ids, (size_t)nid * 8))
      return pick;
    tSpawnIdClass idClass = (tSpawnIdClass)(g_base + RVA_SPAWN_ID_CLASS);
    tSpawnIdTier idTier = (tSpawnIdTier)(g_base + RVA_SPAWN_ID_TIER);
    int picked = ShipClassIndex(idClass(dataset, ids[pick]));
    int result = (int)pick, resultClass = picked;

    // The enemy players: unbalanced when one class holds >= 2 of them and at
    // least half.
    int enemy = 3 - team, total = 0, top = -1;
    for (int c = 0; c < 5; ++c) {
      total += g_humanClasses[enemy][c];
      if (top < 0 || g_humanClasses[enemy][c] > g_humanClasses[enemy][top])
        top = c;
    }
    int topN = top >= 0 ? g_humanClasses[enemy][top] : 0;
    if (picked >= 0 && topN >= 2 && topN * 2 >= total) {
      // The bot's own team, as the game counts it: players' classes and every
      // other bot's current or last ship.
      int own[5];
      memcpy(own, g_humanClasses[team], sizeof own);
      for (int i = 0; i < n && i < 512; ++i)
        if (i != npc && list[(size_t)i * NPC_ENTRY_SIZE + 8] == team && g_botClass[i] >= 0)
          ++own[g_botClass[i]];
      int cap = *(int32_t *)(gm + OFF_GM_MAX_SPAWNS_PER_CLASS);
      int64_t tier = idTier(dataset, ids[pick]);
      bool already = picked == kCounters[top][0] || picked == kCounters[top][1];
      for (int k = 0; k < 2 && !already; ++k) {
        int want = kCounters[top][k];
        if (cap > 0 && own[want] >= cap)
          continue;
        for (int j = 0; j < nid; ++j)
          if (ShipClassIndex(idClass(dataset, ids[j])) == want && idTier(dataset, ids[j]) == tier) {
            result = j, resultClass = want;
            break;
          }
        if (resultClass == want)
          break;
      }
      if (resultClass != picked)
        Logf("bot class: team %d bot %d -- enemy players lean on %s (%d of %d): %s instead of %s (counter, same tier)",
             team, npc, kClassName[top], topN, total, kClassName[resultClass], kClassName[picked]);
    }
    if (resultClass >= 0)
      g_botClass[npc] = (int8_t)resultClass;
    return (uint32_t)result;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot class: EXCEPTION 0x%08X; the game's pick stands", GetExceptionCode());
  }
  return pick;
}

// ---------------------------------------------------------------------------
// Bots fly real players' fits (2026-12-14, operator: "let them just use the
// skins and loadouts of other players with their officer briefings ... random
// from all players, not the same as the players in the current match"; no
// name changes).
//
// How a bot is fitted (verified in the exe 2026-12-14): the combat scene
// manager's spawn (0x2693A0) calls 0x254B40(scene, shipId, ...,  pawn), which
// finds the bot's FYNPCPawnDataEntry (0xD8 bytes; UYNPCPawnData +0x28
// m_PawnsData, compared by m_shipId exactly as 0x2CF110 does) and copies its
// weapons (+0x88/+0x90) onto the pawn's weapon component, its abilities and
// officer perks (+0x28..+0x80, capped by tier: GetCappedByTierAbility) and its
// vanity (+0x98..+0xD0: bridge, stern, hull, forecastle, emblem, paint,
// pattern, decal) onto the pawn's vanity component and display info.
//
// So for the one call the entry's fields are swapped for a player's: mmogbrain
// picks a random stored loadout of a line ship with the bot's EYShipClass and
// tier from someone not in this match (/battle/botloadout), the host loads each
// asset by path, and after the call the entry gets its own values back (other
// bots share it). The hull stays the bot's; a module only with a fire rule for
// it (see "Ability fire rules"). A slot is only replaced by an
// asset of the same kind (a weapon class for a weapon slot, a mesh part whose
// own m_shipType is the bot's class and whose m_meshType names the slot); a
// missing or refused one keeps the game's value. In the modes of BotAiMode.
//
// Team Elimination: one fit per ship type for the whole match. Its bots are
// spawned anew for every round, and there the winners keep their loadout.
#define RVA_CAP_ABILITY_TO_TIER 0x2FF860 // 0x2FF860-0x2FF8D4: (out class, tier, ability class, flag) -> out
#define RVA_BOT_FIT_FROM_DATASET 0x254B40 // 0x254B40-0x254C4D (+ cold chunks), only caller 0x2693A0
#define NPC_DATA_ENTRY_SIZE 0xD8
typedef void(__fastcall *tBotFitFromDataset)(void *scene, uint64_t shipId, void *a3, void *a4, void *a5, void *pawn);
static tBotFitFromDataset g_origBotFitFromDataset = nullptr;

static bool ClassHasAncestorNamed(UObjectMin *cls, const char *needle) {
  for (int depth = 0; cls && depth < 32 && IsReadable(cls, OFF_USTRUCT_SUPER + 8); ++depth) {
    const char *n = NameText(cls->Name);
    if (n && strstr(n, needle))
      return true;
    cls = *(UObjectMin **)((uint8_t *)cls + OFF_USTRUCT_SUPER);
  }
  return false;
}

// UObject's class: the root of UClass's own super chain.
static UObjectMin *UObjectClass() {
  static UObjectMin *s_cls = nullptr;
  if (s_cls)
    return s_cls;
  UObjectMin *c = ResolveUClassClass();
  for (int depth = 0; c && depth < 16 && IsReadable(c, OFF_USTRUCT_SUPER + 8); ++depth) {
    UObjectMin *super = *(UObjectMin **)((uint8_t *)c + OFF_USTRUCT_SUPER);
    if (!super)
      break;
    c = super;
  }
  return s_cls = c;
}

static UObjectMin *LoadByPath(UObjectMin *objectClass, const char *path) {
  static wchar_t w[512];
  if (!objectClass || !path || !*path || MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 512) <= 0)
    return nullptr;
  __try {
    return (UObjectMin *)((tStaticLoadClass)(g_base + RVA_STATIC_LOAD_CLASS))(objectClass, nullptr, w, nullptr, 0,
                                                                              nullptr, false);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return nullptr;
  }
}

// ---------------------------------------------------------------------------
// Ability fire rules for players' modules on bots (2026-12-14, operator: "cant
// we add the controller to use the abilities?").
//
// A bot fires a module only if its controller has a rule for it (verified in
// the exe): 0x29C5F0(controller, assigned controller class) -- run whenever
// the behaviour tree assigns a controller (Behavior, Skirmish, Flee, ...) --
// copies that class's default m_fireAbilities (+0x860, TArray<FYAIFireAbility>,
// 0xD0 each, plain data after the FTableRowBase vtable; class at +0x10) into
// the live controller (0x278980), caps each rule's class to the bot's tier
// (0x2FF860, within the module's family), and looks it up in the ship's module
// list (+0x870 UClass*, count +0x878). A module with no rule logs "does not
// have ability activation rules" and is never fired.
//
// So rules are borrowed: mmogbrain sends, with a player's modules, the
// controller blueprints whose rules cover them (rulesrc=,
// data/ai/ability_rule_controllers.json); the host loads those classes and
// keeps a copy of every rule by module family (the blueprint name without its
// _T<n> tier suffix). For the one 0x29C5F0 call, the assigned class's default
// rule list is swapped for one with a borrowed rule (class set to the ship's
// own module) for each module the list does not cover, then put back.
// GUESS: a rule written for another bot type (often a PvE one) plays sensibly
// on a TDM bot; m_abilityIndex is kept from the donor.
#define RVA_ASSIGN_CONTROLLER_RULES 0x29C5F0 // 0x29C5F0-0x29C648 (+ chunks); callers 0x2687B7, 0x28E340, 0x2A95E3, 0x77A640
#define FIRE_RULE_SIZE 0xD0
#define OFF_CTRL_FIRE_RULES 0x860
#define OFF_CTRL_SHIP_ABILITIES 0x870
struct FireRuleEntry {
  char family[112];
  uint8_t rule[FIRE_RULE_SIZE];
};
static FireRuleEntry g_fireRules[768];
static int g_fireRuleCount = 0;
static char g_ruleSourcesLoaded[64][200];
static int g_ruleSourceCount = 0;

// "AB_X_Ability_T2_BP_C" -> "AB_X_Ability_BP", "AB_X_Ability_T1_C" ->
// "AB_X_Ability" (some have no _BP); only a trailing _C is the class suffix.
// Same rule as scripts/gen-ai-ability-rules.py and mmogbrain.
static void AbilityFamily(const char *clsName, char *out, size_t outLen) {
  out[0] = 0;
  if (!clsName)
    return;
  _snprintf_s(out, outLen, _TRUNCATE, "%s", clsName);
  size_t n = strlen(out);
  if (n > 2 && !strcmp(out + n - 2, "_C"))
    out[n -= 2] = 0;
  if (n > 6 && !strcmp(out + n - 3, "_BP") && out[n - 6] == '_' && out[n - 5] == 'T' && isdigit((unsigned char)out[n - 4]))
    memmove(out + n - 6, out + n - 3, 4);
  else if (n > 3 && out[n - 3] == '_' && out[n - 2] == 'T' && isdigit((unsigned char)out[n - 1]))
    out[n - 3] = 0;
}

// A module no controller has a rule for borrows a similar module's (from
// mmogbrain's "rulealias=<family> <donor family>"; GUESS, see
// scripts/gen-ai-ability-rules.py).
static char g_ruleAlias[128][2][112];
static int g_ruleAliasCount = 0;

// The module class the fit put into a bot's data entry, by family. A borrowed
// rule must carry THIS (uncapped) class: 0x29C5F0 caps every rule's class to
// the bot's tier (0x2FF860) before comparing it with the ship's modules, which
// 0x254B40 capped from this same class. A rule carrying the ship's already
// capped class matched nothing (2026-12-15: "abilitiesIndexesInUse: ." on
// every warning, 600-870 per match).
static struct {
  char family[112];
  UObjectMin *cls;
} g_fitAbility[256];
static int g_fitAbilityCount = 0;
static void RememberFitAbility(const char *family, UObjectMin *cls) {
  for (int i = 0; i < g_fitAbilityCount; ++i)
    if (!strcmp(g_fitAbility[i].family, family)) {
      g_fitAbility[i].cls = cls;
      return;
    }
  if (g_fitAbilityCount < 256) {
    _snprintf_s(g_fitAbility[g_fitAbilityCount].family, 112, _TRUNCATE, "%s", family);
    g_fitAbility[g_fitAbilityCount++].cls = cls;
  }
}
static UObjectMin *FitAbilityClass(const char *family) {
  for (int i = 0; i < g_fitAbilityCount; ++i)
    if (!strcmp(g_fitAbility[i].family, family))
      return g_fitAbility[i].cls;
  return nullptr;
}

// ...and per bot: bots carry different levels of one module, so the class must
// come from THIS bot's fit (2026-12-15 11:59: "ship has X_BP_C, ours X_T5" --
// the per-family memory held another bot's module). Keyed by the pawn the fit
// was for (0x254B40's last argument; the controller's pawn at +0x3C8).
static struct {
  void *pawn;
  UObjectMin *cls[4];
} g_pawnFit[128];
static int g_pawnFitNext = 0;
static void RememberPawnFit(void *pawn, UObjectMin *const cls[4]) {
  int slot = -1;
  for (int i = 0; i < 128 && slot < 0; ++i)
    if (g_pawnFit[i].pawn == pawn)
      slot = i;
  if (slot < 0)
    slot = g_pawnFitNext++ % 128;
  g_pawnFit[slot].pawn = pawn;
  memcpy(g_pawnFit[slot].cls, cls, sizeof g_pawnFit[slot].cls);
}
static UObjectMin *PawnFitClass(void *pawn, const char *family) {
  if (!pawn)
    return nullptr;
  for (int i = 0; i < 128; ++i)
    if (g_pawnFit[i].pawn == pawn) {
      for (UObjectMin *c : g_pawnFit[i].cls) {
        char f[112];
        AbilityFamily(c ? NameText(c->Name) : nullptr, f, sizeof f);
        if (c && !strcmp(f, family))
          return c;
      }
      return nullptr;
    }
  return nullptr;
}

static const FireRuleEntry *FireRuleFor(const char *family) {
  for (int pass = 0; pass < 2 && family; ++pass) {
    for (int i = 0; i < g_fireRuleCount; ++i)
      if (!strcmp(g_fireRules[i].family, family))
        return &g_fireRules[i];
    const char *donor = nullptr;
    for (int i = 0; i < g_ruleAliasCount && !donor; ++i)
      if (!strcmp(g_ruleAlias[i][0], family))
        donor = g_ruleAlias[i][1];
    family = donor;
  }
  return nullptr;
}

// Load one rule-source controller class and file its default rules by family.
static void LoadRuleSource(UObjectMin *uclass, const char *path) {
  for (int i = 0; i < g_ruleSourceCount; ++i)
    if (!strcmp(g_ruleSourcesLoaded[i], path))
      return;
  if (g_ruleSourceCount < 64)
    _snprintf_s(g_ruleSourcesLoaded[g_ruleSourceCount++], 200, _TRUNCATE, "%s", path);
  UObjectMin *cls = LoadByPath(uclass, path);
  uint8_t *cdo = cls && IsReadable((uint8_t *)cls + OFF_UCLASS_DEFAULT_OBJECT, 8)
                     ? *(uint8_t **)((uint8_t *)cls + OFF_UCLASS_DEFAULT_OBJECT) : nullptr;
  if (!cdo || !IsReadable(cdo + OFF_CTRL_FIRE_RULES, 0x10)) {
    Logf("ability rules: %s -- %s; its rules are not available", path, cls ? "no default object" : "did not load");
    return;
  }
  uint8_t *rules = *(uint8_t **)(cdo + OFF_CTRL_FIRE_RULES);
  int n = *(int32_t *)(cdo + OFF_CTRL_FIRE_RULES + 8), added = 0;
  if (!rules || n <= 0 || n > 256 || !IsReadable(rules, (size_t)n * FIRE_RULE_SIZE))
    return;
  for (int i = 0; i < n && g_fireRuleCount < (int)(sizeof g_fireRules / sizeof g_fireRules[0]); ++i) {
    UObjectMin *ab = *(UObjectMin **)(rules + (size_t)i * FIRE_RULE_SIZE + 0x10);
    char fam[112];
    AbilityFamily(ab && IsReadable(ab, sizeof(UObjectMin)) ? NameText(ab->Name) : nullptr, fam, sizeof fam);
    if (!fam[0] || FireRuleFor(fam))
      continue;
    FireRuleEntry &e = g_fireRules[g_fireRuleCount++];
    _snprintf_s(e.family, sizeof e.family, _TRUNCATE, "%s", fam);
    memcpy(e.rule, rules + (size_t)i * FIRE_RULE_SIZE, FIRE_RULE_SIZE);
    ++added;
  }
  Logf("ability rules: %s -- %d rules, %d new families (library %d)", NameText(cls->Name) ? NameText(cls->Name) : path, n,
       added, g_fireRuleCount);
}


// The same for the controller's FIRST check: AYNPCAIController::Possess
// (0x295840, vtable +0x668, called by the spawn 0x2693A0 right after +0x640)
// runs the identical match on the controller's own copy of its rules (+0x860,
// made when it was constructed), not through 0x29C5F0 (2026-12-15 12:22: 172
// warnings left, while the 0x29C5F0 diagnostic found no miss). Before it runs,
// that copy is replaced -- through the engine's own TArray<FYAIFireAbility>
// assignment 0x278980, so the engine owns the new array -- by itself plus a
// rule for each module fitted to this controller's pawn that it has no exact
// rule for.
#define RVA_NPC_POSSESS_RULES 0x295840 // prologue chunk 0x295840-0x295850 (+ chained), vtable +0x668
#define RVA_FIRE_RULES_ASSIGN 0x278980 // 0x278980-0x278996: TArray<FYAIFireAbility>::operator=(dst, src)
typedef void(__fastcall *tNpcPossessRules)(void *ctrl, void *arg);
static tNpcPossessRules g_origNpcPossessRules = nullptr;

static void __fastcall HookNpcPossessRules(void *ctrlArg, void *arg) {
  static uint8_t s_buf[64 * FIRE_RULE_SIZE];
  __try {
    uint8_t *ctrl = (uint8_t *)ctrlArg;
    void *pawn = ctrl && IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(void **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr;
    int slot = -1;
    for (int i = 0; pawn && i < 128 && slot < 0; ++i)
      if (g_pawnFit[i].pawn == pawn)
        slot = i;
    for (int i = 0; slot < 0 && arg && i < 128; ++i) // the spawn passes the pawn too (0x2693A0)
      if (g_pawnFit[i].pawn == arg)
        slot = i;
    if (slot >= 0 && IsReadable(ctrl + OFF_CTRL_FIRE_RULES, 0x10)) {
      uint8_t *rules = *(uint8_t **)(ctrl + OFF_CTRL_FIRE_RULES);
      int n = *(int32_t *)(ctrl + OFF_CTRL_FIRE_RULES + 8);
      if (n >= 0 && n + 4 <= 64 && (n == 0 || (rules && IsReadable(rules, (size_t)n * FIRE_RULE_SIZE)))) {
        if (n > 0)
          memcpy(s_buf, rules, (size_t)n * FIRE_RULE_SIZE);
        int total = n;
        for (UObjectMin *fit : g_pawnFit[slot].cls) {
          if (!fit)
            continue;
          char fam[112];
          AbilityFamily(NameText(fit->Name), fam, sizeof fam);
          const uint8_t *tmpl = nullptr;
          bool exact = false;
          for (int i = 0; i < n && !exact; ++i) {
            UObjectMin *rc = *(UObjectMin **)(rules + (size_t)i * FIRE_RULE_SIZE + 0x10);
            exact = rc == fit;
            char rf[112];
            AbilityFamily(rc && IsReadable(rc, sizeof(UObjectMin)) ? NameText(rc->Name) : nullptr, rf, sizeof rf);
            if (!tmpl && rf[0] && !strcmp(rf, fam))
              tmpl = rules + (size_t)i * FIRE_RULE_SIZE;
          }
          const FireRuleEntry *lib = FireRuleFor(fam);
          if (exact || (!tmpl && !lib))
            continue;
          uint8_t *r = s_buf + (size_t)total * FIRE_RULE_SIZE;
          memcpy(r, tmpl ? tmpl : lib->rule, FIRE_RULE_SIZE);
          *(UObjectMin **)(r + 0x10) = fit;
          ++total;
        }
        if (total > n) {
          struct {
            uint8_t *data;
            int32_t num, max;
          } src = {s_buf, total, total};
          ((void *(__fastcall *)(void *, void *))(g_base + RVA_FIRE_RULES_ASSIGN))(ctrl + OFF_CTRL_FIRE_RULES, &src);
          static int s_logged = 0;
          if (s_logged++ < 20)
            Logf("ability rules: possess -- %s gets %d rule(s) for its fitted modules", ClassNameOf(ctrl), total - n);
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ability rules: EXCEPTION 0x%08X before possess; the controller's own rules", GetExceptionCode());
  }
  g_origNpcPossessRules(ctrlArg, arg);
}

typedef void(__fastcall *tAssignControllerRules)(void *ctrl, void *cls);
static tAssignControllerRules g_origAssignControllerRules = nullptr;

static void __fastcall HookAssignControllerRules(void *ctrlArg, void *clsArg) {
  static uint8_t s_buf[64 * FIRE_RULE_SIZE];
  uint8_t *cdo = nullptr, saved[0x10];
  bool swapped = false;
  __try {
    uint8_t *ctrl = (uint8_t *)ctrlArg, *cls = (uint8_t *)clsArg;
    if (g_fireRuleCount > 0 && ctrl && cls && IsReadable(cls + OFF_UCLASS_DEFAULT_OBJECT, 8) &&
        IsReadable(ctrl + OFF_CTRL_SHIP_ABILITIES, 0x10)) {
      cdo = *(uint8_t **)(cls + OFF_UCLASS_DEFAULT_OBJECT);
      UObjectMin **ship = *(UObjectMin ***)(ctrl + OFF_CTRL_SHIP_ABILITIES);
      int nShip = *(int32_t *)(ctrl + OFF_CTRL_SHIP_ABILITIES + 8);
      if (cdo && IsReadable(cdo + OFF_CTRL_FIRE_RULES, 0x10) && ship && nShip > 0 && nShip <= 16 &&
          IsReadable(ship, (size_t)nShip * 8)) {
        uint8_t *rules = *(uint8_t **)(cdo + OFF_CTRL_FIRE_RULES);
        int n = *(int32_t *)(cdo + OFF_CTRL_FIRE_RULES + 8);
        if (n >= 0 && n + nShip <= 64 && (n == 0 || (rules && IsReadable(rules, (size_t)n * FIRE_RULE_SIZE)))) {
          if (n > 0)
            memcpy(s_buf, rules, (size_t)n * FIRE_RULE_SIZE);
          int total = n;
          for (int k = 0; k < nShip; ++k) {
            UObjectMin *ab = ship[k];
            char fam[112];
            AbilityFamily(ab && IsReadable(ab, sizeof(UObjectMin)) ? NameText(ab->Name) : nullptr, fam, sizeof fam);
            if (!fam[0])
              continue;
            // Only modules our fit gave this bot. A rule must carry exactly
            // the fitted class: the controller's own rule for the family is
            // written for its own module's level (X_T1) and capping only
            // lowers a level, so it never matches a player's X_T3 (2026-12-15
            // 11:30, tier III bots: 800 warnings, 2-3 of 4 modules in use).
            void *botPawn = IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(void **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr;
            UObjectMin *fitCls = PawnFitClass(botPawn, fam);
            if (!fitCls) {
              // The bot's own module. Only when the assigned controller has no
              // rule for its family at all -- the behaviour tree hands e.g. a
              // Dreadnought the Artillery Flee controller (VH_TDM_
              // SniperLightHunter_Flee, 42 warnings on 2026-12-15 13:19, 64 on
              // 12-14 before any player fits): a library rule with the ship's
              // own class (own modules are already at the bot's tier).
              bool anyFamily = false;
              for (int i = 0; i < n && !anyFamily; ++i) {
                UObjectMin *rc = *(UObjectMin **)(rules + (size_t)i * FIRE_RULE_SIZE + 0x10);
                char rf[112];
                AbilityFamily(rc && IsReadable(rc, sizeof(UObjectMin)) ? NameText(rc->Name) : nullptr, rf, sizeof rf);
                anyFamily = rf[0] && !strcmp(rf, fam);
              }
              const FireRuleEntry *own = anyFamily ? nullptr : FireRuleFor(fam);
              if (!own)
                continue;
              uint8_t *r = s_buf + (size_t)total * FIRE_RULE_SIZE;
              memcpy(r, own->rule, FIRE_RULE_SIZE);
              *(UObjectMin **)(r + 0x10) = ab;
              ++total;
              continue;
            }
            const uint8_t *tmpl = nullptr;
            bool exact = false;
            for (int i = 0; i < n && !exact; ++i) {
              UObjectMin *rc = *(UObjectMin **)(rules + (size_t)i * FIRE_RULE_SIZE + 0x10);
              if (rc == fitCls || rc == ab) {
                exact = true;
                break;
              }
              char rf[112];
              AbilityFamily(rc && IsReadable(rc, sizeof(UObjectMin)) ? NameText(rc->Name) : nullptr, rf, sizeof rf);
              if (!tmpl && rf[0] && !strcmp(rf, fam))
                tmpl = rules + (size_t)i * FIRE_RULE_SIZE; // the controller's own rule for this module: preferred
            }
            if (exact)
              continue;
            const FireRuleEntry *lib = FireRuleFor(fam);
            if (!tmpl && !lib)
              continue;
            uint8_t *r = s_buf + (size_t)total * FIRE_RULE_SIZE;
            memcpy(r, tmpl ? tmpl : lib->rule, FIRE_RULE_SIZE);
            *(UObjectMin **)(r + 0x10) = fitCls;
            ++total;
            static int s_logged = 0;
            if (s_logged++ < 60)
              Logf("ability rules: %s gets a borrowed rule for %s (rule class %s, ship has %s, index %d)",
                   NameText(((UObjectMin *)cls)->Name), fam, NameText(fitCls->Name), NameText(ab->Name),
                   *(int32_t *)(r + 0x08));
          }
          if (total > n) {
            memcpy(saved, cdo + OFF_CTRL_FIRE_RULES, 0x10);
            *(uint8_t **)(cdo + OFF_CTRL_FIRE_RULES) = s_buf;
            *(int32_t *)(cdo + OFF_CTRL_FIRE_RULES + 8) = total;
            *(int32_t *)(cdo + OFF_CTRL_FIRE_RULES + 12) = 64;
            swapped = true;
          }
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ability rules: EXCEPTION 0x%08X preparing rules; the controller's own", GetExceptionCode());
    if (swapped)
      memcpy(cdo + OFF_CTRL_FIRE_RULES, saved, 0x10);
    swapped = false;
  }
  g_origAssignControllerRules(ctrlArg, clsArg);
  if (swapped)
    memcpy(cdo + OFF_CTRL_FIRE_RULES, saved, 0x10);
  // Diagnostic: a ship module the live (tier-capped) rules still miss.
  __try {
    static int s_missLogged = 0;
    uint8_t *ctrl = (uint8_t *)ctrlArg;
    if (s_missLogged < 40 && ctrl && IsReadable(ctrl + OFF_CTRL_FIRE_RULES, 0x20)) {
      uint8_t *live = *(uint8_t **)(ctrl + OFF_CTRL_FIRE_RULES);
      int nl = *(int32_t *)(ctrl + OFF_CTRL_FIRE_RULES + 8);
      UObjectMin **ship = *(UObjectMin ***)(ctrl + OFF_CTRL_SHIP_ABILITIES);
      int ns = *(int32_t *)(ctrl + OFF_CTRL_SHIP_ABILITIES + 8);
      if (live && nl >= 0 && nl <= 64 && ship && ns > 0 && ns <= 16 && IsReadable(live, (size_t)nl * FIRE_RULE_SIZE) &&
          IsReadable(ship, (size_t)ns * 8))
        for (int k = 0; k < ns; ++k) {
          bool found = false;
          char fam[112], same[200] = "";
          AbilityFamily(ship[k] ? NameText(ship[k]->Name) : nullptr, fam, sizeof fam);
          for (int i = 0; i < nl && !found; ++i) {
            UObjectMin *rc = *(UObjectMin **)(live + (size_t)i * FIRE_RULE_SIZE + 0x10);
            found = rc == ship[k];
            char rf[112];
            AbilityFamily(rc && IsReadable(rc, sizeof(UObjectMin)) ? NameText(rc->Name) : nullptr, rf, sizeof rf);
            if (!found && fam[0] && !strcmp(rf, fam))
              _snprintf_s(same, sizeof same, _TRUNCATE, "%s", NameText(rc->Name));
          }
          if (!found && ship[k] && s_missLogged++ < 40)
            Logf("ability rules: %s still has no rule for %s (live rule of that family: %s; ours: %s)",
                 NameText(((UObjectMin *)clsArg)->Name), NameText(ship[k]->Name), same[0] ? same : "none",
                 PawnFitClass(IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(void **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr, fam)
                     ? NameText(PawnFitClass(*(void **)(ctrl + OFF_CONTROLLER_PAWN), fam)->Name)
                     : "none");
        }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

static void __fastcall HookBotFitFromDataset(void *sceneArg, uint64_t shipId, void *a3, void *a4, void *a5, void *pawn) {
  uint8_t saved[NPC_DATA_ENTRY_SIZE];
  UObjectMin *fitAb[4] = {};
  uint8_t *entry = nullptr;
  __try {
    uint8_t *scene = (uint8_t *)sceneArg;
    uint8_t *gs = scene ? GameStateForPRI(scene) : nullptr;
    int type = gs && IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) ? gs[OFF_GS_GAME_MODE_TYPE] : -1;
    uint8_t *dataset = scene && IsReadable(scene + 0x3D0, 8) ? *(uint8_t **)(scene + 0x3D0) : nullptr;
    if (BotAiMode(type) && dataset && IsReadable(dataset + 0x28, 0x10)) {
      uint8_t *data = *(uint8_t **)(dataset + 0x28);
      int count = *(int32_t *)(dataset + 0x30);
      if (data && count > 0 && count < 4096 && IsReadable(data, (size_t)count * NPC_DATA_ENTRY_SIZE))
        for (int i = 0; i < count; ++i)
          if (*(uint64_t *)(data + (size_t)i * NPC_DATA_ENTRY_SIZE) == shipId) {
            entry = data + (size_t)i * NPC_DATA_ENTRY_SIZE;
            break;
          }
    }
    if (entry) {
      memcpy(saved, entry, sizeof saved);
      int shipClass = entry[0x10];
      int tier = (int)((tSpawnIdTier)(g_base + RVA_SPAWN_ID_TIER))(dataset, shipId);
      // The bot's hull is a precast loadout (UYNPCPawnData +0x38
      // m_shipClassLoadouts[i], the same index; 0x2D2D50 reads its tier from
      // the default object's item id, vtable +0x1E8). Its id lets mmogbrain
      // pick a loadout of the very same ship first.
      int32_t precast = 0;
      int index = (int)((entry - *(uint8_t **)(dataset + 0x28)) / NPC_DATA_ENTRY_SIZE);
      if (IsReadable(dataset + 0x38, 0x10) && index < *(int32_t *)(dataset + 0x40)) {
        uint8_t *cls = (*(uint8_t ***)(dataset + 0x38))[index];
        uint8_t *cdo = cls && IsReadable(cls + OFF_UCLASS_DEFAULT_OBJECT, 8) ? *(uint8_t **)(cls + OFF_UCLASS_DEFAULT_OBJECT) : nullptr;
        if (cdo && IsReadable(cdo, 8) && IsReadable(*(uint8_t **)cdo + 0x1E8, 8))
          precast = ((int32_t(__fastcall *)(void *))(*(void ***)cdo)[0x1E8 / 8])(cdo);
      }
      char match[96] = "", path[200], body[8192];
      MatchIDFromCommandLine(match, sizeof match);
      _snprintf_s(path, sizeof path, _TRUNCATE, "/battle/botloadout?class=%d&tier=%d&precast=%d&match=%s", shipClass, tier,
                  (int)precast, match);
      const char *idName = NameText(*(FNameMin *)&shipId);
      static struct {
        uint64_t shipId;
        char body[8192];
      } s_teFits[64];
      static int s_teFitCount = 0;
      bool got = false;
      if (type == YGMT_TEAM_ELIMINATION)
        for (int i = 0; i < s_teFitCount && !got; ++i)
          if (s_teFits[i].shipId == shipId) {
            memcpy(body, s_teFits[i].body, sizeof body);
            got = true;
          }
      if (!got && (got = HttpGetLoopback(path, body, sizeof body)) && type == YGMT_TEAM_ELIMINATION && s_teFitCount < 64) {
        s_teFits[s_teFitCount].shipId = shipId;
        memcpy(s_teFits[s_teFitCount++].body, body, sizeof body);
      }
      if (!got) {
        Logf("bot fit: %s (class %d, tier %d) -- no player loadout from mmogbrain; the bot's own fit", idName ? idName : "?",
             shipClass, tier);
        entry = nullptr;
      } else {
        UObjectMin *uclass = ResolveUClassClass(), *uobject = UObjectClass();
        struct ClassSlot {
          const char *key, *kind;
          int off;
        };
        static const ClassSlot kSlots[] = {
            // Abilities only with a fire rule for them (see "Ability fire
            // rules"): without one, the "does not have ability activation
            // rules" warning went from ~20 to ~790 per match (2026-12-14) and
            // the modules went unused. Officer perks are passive.
            {"weapon_primary", "Weapon", 0x88},     {"weapon_secondary", "Weapon", 0x90},
            {"ability_primary", "Abilit", 0x28},    {"ability_secondary", "Abilit", 0x30},
            {"ability_perimeter", "Abilit", 0x38},  {"ability_internal", "Abilit", 0x40},
            {"perk_first", "Perk", 0x68},           {"perk_weapon", "Perk", 0x70},
            {"perk_navigation", "Perk", 0x78},      {"perk_engineer", "Perk", 0x80},
        };
        char v[512], row[16] = "?";
        FieldValue(body, "row", row, sizeof row);
        int items = 0, itemsOffered = 0, skins = 0, skinsOffered = 0, ownModules = 0;
        memset(fitAb, 0, sizeof fitAb);
        // The controllers whose fire rules cover the player's modules.
        for (const char *line = body; line && *line;) {
          const char *end = strchr(line, '\n');
          size_t len = end ? (size_t)(end - line) : strlen(line);
          if (len > 8 && !strncmp(line, "rulesrc=", 8) && len - 8 < sizeof v) {
            memcpy(v, line + 8, len - 8);
            v[len - 8] = 0;
            LoadRuleSource(uclass, v);
          } else if (len > 10 && !strncmp(line, "rulealias=", 10) && len - 10 < sizeof v) {
            memcpy(v, line + 10, len - 10);
            v[len - 10] = 0;
            char *sp = strchr(v, ' ');
            if (sp) {
              *sp = 0;
              bool known = false;
              for (int i = 0; i < g_ruleAliasCount && !known; ++i)
                known = !strcmp(g_ruleAlias[i][0], v);
              if (!known && g_ruleAliasCount < 128) {
                _snprintf_s(g_ruleAlias[g_ruleAliasCount][0], 112, _TRUNCATE, "%s", v);
                _snprintf_s(g_ruleAlias[g_ruleAliasCount][1], 112, _TRUNCATE, "%s", sp + 1);
                ++g_ruleAliasCount;
                Logf("ability rules: %s has no rule of its own; borrows %s's (GUESS)", v, sp + 1);
              }
            }
          }
          line = end ? end + 1 : nullptr;
        }
        for (const ClassSlot &k : kSlots) {
          if (!FieldValue(body, k.key, v, sizeof v))
            continue;
          ++itemsOffered;
          UObjectMin *cls = LoadByPath(uclass, v);
          if (cls && k.kind[0] == 'A') {
            // Cap the module to the bot's tier the way 0x29C5F0 caps every
            // fire rule (0x2FF860 with the controller's tier): a tier I bot
            // with a player's _T2 module kept _T2 on the ship while its rules
            // were capped to _T1, so none matched (2026-12-15, 738 warnings
            // with the right class names in the rules).
            UObjectMin *capped = nullptr;
            __try {
              ((void **(__fastcall *)(void **, int, void *, char))(g_base + RVA_CAP_ABILITY_TO_TIER))((void **)&capped, tier,
                                                                                                    cls, 0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
              capped = nullptr;
            }
            static int s_capLogged = 0;
            if (capped && capped != cls && s_capLogged++ < 20)
              Logf("bot fit: %s capped to tier %d: %s", NameText(cls->Name), tier, NameText(capped->Name));
            if (capped)
              cls = capped;
            char fam[112];
            AbilityFamily(NameText(cls->Name), fam, sizeof fam);
            if (!FireRuleFor(fam)) {
              ++ownModules; // no rule to fire it with: the bot keeps its own
              continue;
            }
            RememberFitAbility(fam, cls);
            if (k.off >= 0x28 && k.off <= 0x40)
              fitAb[(k.off - 0x28) / 8] = cls;
          }
          if (cls && ClassHasAncestorNamed(cls, k.kind)) {
            *(UObjectMin **)(entry + k.off) = cls;
            ++items;
          } else {
            Logf("bot fit: %s %s=%s -- %s; the bot's own", idName ? idName : "?", k.key, v, cls ? "not that kind" : "did not load");
          }
        }
        struct VanitySlot {
          const char *key, *kind;
          int off;
        };
        static const VanitySlot kVanity[] = {{"emblem", "YShipVanityEmblem", 0xB8},
                                             {"paint", "YShipVanityPaint", 0xC0},
                                             {"pattern", "YShipVanityPattern", 0xC8},
                                             {"decal", "YShipVanityDecal", 0xD0}};
        for (const VanitySlot &k : kVanity) {
          if (!FieldValue(body, k.key, v, sizeof v))
            continue;
          ++skinsOffered;
          UObjectMin *obj = LoadByPath(uobject, v);
          if (obj && ClassChainContains(obj, k.kind)) {
            *(UObjectMin **)(entry + k.off) = obj;
            ++skins;
          }
        }
        // Mesh parts (UYShipVanityMeshPart: +0x140 m_shipType, +0x141
        // m_meshType 0 hull, 1 stern, 2 forecastle, 3 bridge).
        static const int kMeshSlot[4] = {0xA8, 0xA0, 0xB0, 0x98};
        for (const char *line = body; line && *line;) {
          const char *end = strchr(line, '\n');
          size_t len = end ? (size_t)(end - line) : strlen(line);
          if (len > 5 && !strncmp(line, "mesh=", 5) && len - 5 < sizeof v) {
            memcpy(v, line + 5, len - 5);
            v[len - 5] = 0;
            ++skinsOffered;
            UObjectMin *obj = LoadByPath(uobject, v);
            if (obj && ClassChainContains(obj, "YShipVanityMeshPart") && IsReadable((uint8_t *)obj + 0x140, 2)) {
              int partClass = ((uint8_t *)obj)[0x140], partType = ((uint8_t *)obj)[0x141];
              if (partClass == shipClass && partType >= 0 && partType < 4) {
                *(UObjectMin **)(entry + kMeshSlot[partType]) = obj;
                ++skins;
              } else {
                Logf("bot fit: %s mesh part %s is for class %d slot %d; not used", idName ? idName : "?", v, partClass, partType);
              }
            }
          }
          line = end ? end + 1 : nullptr;
        }
        char same[8] = "0";
        FieldValue(body, "same_ship", same, sizeof same);
        Logf("bot fit: %s (class %d, tier %d, precast %d) <- player loadout %s (%s): %d of %d items (%d modules kept: no fire rule), "
             "%d of %d skin parts",
             idName ? idName : "?", shipClass, tier, (int)precast, row, same[0] == '1' ? "same ship" : "same class and tier",
             items, itemsOffered, ownModules, skins, skinsOffered);
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot fit: EXCEPTION 0x%08X preparing a player loadout; the bot's own fit", GetExceptionCode());
    if (entry)
      memcpy(entry, saved, sizeof saved);
    entry = nullptr;
  }
  g_origBotFitFromDataset(sceneArg, shipId, a3, a4, a5, pawn);
  if (entry && (fitAb[0] || fitAb[1] || fitAb[2] || fitAb[3]))
    RememberPawnFit(pawn, fitAb);
  if (entry)
    memcpy(entry, saved, sizeof saved);
}

// ---------------------------------------------------------------------------
// Bot pathfinding: the host's own player is no path helper (phase 3,
// 2026-12-14).
//
// Bots' paths are computed by the PLAYERS' clients (verified in the exe,
// YDNSearchManager): a path request (0x2A0DA0) asks the N least-loaded
// entries of the manager's client list (0x28B230; list +0x5C0, 0xC each:
// weak PlayerController, float load at +8; built by 0x296C00 from every
// player controller) with Client_StartDistributedPath and waits up to 3 s
// (pending list +0x5B0, 0x28 each); no answer by then and the bot gets an
// empty path (0x28C430). Our host has a player controller of its own (the
// shipping game exe always makes a local player; the original servers did
// not), so it is in that list; a request sent to it runs locally and stops at
// "Client_StartDistributedPath called on a dedicated server" (10-14 per TDM
// match, 2026-12-14) -- that copy is never answered.
//
// Fix: before each pick, the local controller (no net connection) is marked
// fully loaded, so it is only chosen when the real clients are not enough.
// The list itself is left as the game built it (removing the entry would make
// 0x28B230 rebuild it on every request: it compares its size with the
// world's player count).
//
// Measured per match, logged every 60 s: path requests, answered in time,
// timed out (an empty path for the bot), no client to ask.
#define RVA_DN_PICK_CLIENTS 0x28B230    // 0x28B230-0x28B593, (mgr, out TArray, int n); also calls itself
#define RVA_DN_AVAILABLE_CLIENTS 0x28ACF0 // 0x28ACF0-0x28ADFB, (mgr, out TArray, int n); only caller 0x2A0DA0
#define RVA_DN_TAKE_PATH_RESULT 0x28C430 // 0x28C430-0x28C46A, (mgr, path id, out path, out flag) -> 1 done
#define OFF_DN_CLIENTS 0x5C0
#define OFF_DN_PENDING 0x5B0
#define OFF_WORLD_TIME_SECONDS 0x8C0

typedef void *(__fastcall *tDnPick)(void *mgr, void *out, int n);
static tDnPick g_origDnPickClients = nullptr, g_origDnAvailableClients = nullptr;
typedef uint64_t(__fastcall *tDnTakeResult)(void *mgr, int pathId, void *outPath, uint8_t *outFlag);
static tDnTakeResult g_origDnTakePathResult = nullptr;
static struct {
  int requests, noClient, asked, answered, timedOut, localMarked;
} g_pathStats, g_pathStatsMatch;

static UObjectMin *WeakObject(const int32_t *weak) {
  FUObjectArrayMin *arr = GObjects();
  int idx = weak[0];
  if (!arr || !arr->Objects || idx < 0 || idx >= arr->NumElements)
    return nullptr;
  FUObjectItemMin &item = arr->Objects[idx];
  return item.SerialNumber == weak[1] ? item.Object : nullptr;
}

static void *__fastcall HookDnPickClients(void *mgr, void *out, int n) {
  __try {
    uint8_t *m = (uint8_t *)mgr;
    if (m && IsReadable(m + OFF_DN_CLIENTS, 0x10)) {
      uint8_t *list = *(uint8_t **)(m + OFF_DN_CLIENTS);
      int count = *(int32_t *)(m + OFF_DN_CLIENTS + 8);
      if (list && count > 0 && count < 256 && IsReadable(list, (size_t)count * 0xC))
        for (int i = 0; i < count; ++i) {
          uint8_t *e = list + (size_t)i * 0xC;
          UObjectMin *pc = WeakObject((int32_t *)e);
          if (pc && IsReadable((uint8_t *)pc + OFF_PC_NETCONNECTION, 8) &&
              !*(void **)((uint8_t *)pc + OFF_PC_NETCONNECTION) && *(float *)(e + 8) < 1e30f) {
            *(float *)(e + 8) = 3.0e38f; // no connection: the host's own controller
            ++g_pathStats.localMarked;
          }
        }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return g_origDnPickClients(mgr, out, n);
}

static void *__fastcall HookDnAvailableClients(void *mgr, void *out, int n) {
  void *r = g_origDnAvailableClients(mgr, out, n);
  __try {
    int got = out && IsReadable((uint8_t *)out + 8, 4) ? *(int32_t *)((uint8_t *)out + 8) : 0;
    if (got > 0)
      ++g_pathStats.requests, g_pathStats.asked += got;
    else
      ++g_pathStats.noClient;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return r;
}

static uint64_t __fastcall HookDnTakePathResult(void *mgr, int pathId, void *outPath, uint8_t *outFlag) {
  int outcome = 0; // 1 answered, 2 timed out
  __try {
    uint8_t *m = (uint8_t *)mgr;
    if (m && IsReadable(m + OFF_DN_PENDING, 0x10)) {
      uint8_t *list = *(uint8_t **)(m + OFF_DN_PENDING);
      int count = *(int32_t *)(m + OFF_DN_PENDING + 8);
      if (list && count > 0 && count < 4096 && IsReadable(list, (size_t)count * 0x28))
        for (int i = 0; i < count; ++i) {
          uint8_t *e = list + (size_t)i * 0x28;
          if (*(int32_t *)e != pathId)
            continue;
          if (*(int32_t *)(e + 0x20) != 0) { // 0x28C430 tests (float)int == 0
            outcome = 1;
          } else {
            uint8_t *world = (uint8_t *)((void *(__fastcall *)(void *))(*(void ***)m)[0x108 / 8])(m);
            if (world && IsReadable(world + OFF_WORLD_TIME_SECONDS, 4) &&
                *(float *)(world + OFF_WORLD_TIME_SECONDS) - *(float *)(e + 0x1C) > *(float *)(e + 0x18))
              outcome = 2;
          }
          break;
        }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  uint64_t r = g_origDnTakePathResult(mgr, pathId, outPath, outFlag);
  if (outcome == 1)
    ++g_pathStats.answered;
  else if (outcome == 2)
    ++g_pathStats.timedOut;
  return r;
}

static void PathStatsTick(uint8_t *gm) {
  static DWORD s_last = 0;
  static void *s_gm = nullptr;
  DWORD now = GetTickCount();
  if (s_gm != gm) {
    s_gm = gm;
    memset(&g_pathStatsMatch, 0, sizeof g_pathStatsMatch);
    s_last = now;
  }
  if (now - s_last < 60000)
    return;
  s_last = now;
  auto &a = g_pathStats, &t = g_pathStatsMatch;
  t.requests += a.requests, t.noClient += a.noClient, t.asked += a.asked, t.answered += a.answered,
      t.timedOut += a.timedOut, t.localMarked += a.localMarked;
  if (a.requests || a.noClient || a.timedOut)
    Logf("bot paths: last minute %d requests (%.1f clients each), %d answered, %d timed out, %d with no client | match %d / "
         "%d / %d / %d; host's own controller skipped %d times",
         a.requests, a.requests ? (double)a.asked / a.requests : 0.0, a.answered, a.timedOut, a.noClient, t.requests,
         t.answered, t.timedOut, t.noClient, t.localMarked);
  memset(&a, 0, sizeof a);
}

// ---------------------------------------------------------------------------
// Stuck bots (phase 3 of the bot work, 2026-12-16): measured, not changed.
//
// Every 5 s the position of every living bot (NPC controller with a pawn).
// A bot counts as stuck when it moved less than 2000 units (20 m) over the
// last 20 s, not counting its first 30 s (arrival from orbit). Each episode is
// logged once when it starts (ship, controller, position) and once when it
// ends (moving again, or the pawn gone); every 60 s a summary per ship class.
// GUESS: the thresholds. Artillery may hold still on purpose, so classes are
// reported apart rather than any being left out.
#define STUCK_SAMPLE_MS 5000
#define STUCK_WINDOW 5 // samples = 20 s
#define STUCK_MIN_MOVE 2000.0f
struct StuckTrack {
  void *pawn;
  float pos[STUCK_WINDOW][3];
  int count;
  DWORD firstSeen, stuckSince;
  bool seen, stuck;
  int cls; // 0 Dreadnought .. 4 Destroyer, -1 unknown
};
static StuckTrack g_stuck[256];
static void *g_stuckGm = nullptr;
static struct {
  int episodes, stuckSamples[5], aliveSamples[5];
} g_stuckMin, g_stuckMatch;

static int PawnClassIndex(const char *n) {
  if (!n)
    return -1;
  if (strstr(n, "Dread"))
    return 0;
  if (strstr(n, "Scout"))
    return 1;
  if (strstr(n, "Sniper"))
    return 2;
  if (strstr(n, "Support"))
    return 3;
  if (strstr(n, "Assault"))
    return 4;
  return -1;
}

static void StuckBotsTick(uint8_t *gm) {
  static DWORD s_last = 0, s_lastSummary = 0;
  DWORD now = GetTickCount();
  if (g_stuckGm != gm) {
    g_stuckGm = gm;
    memset(g_stuck, 0, sizeof g_stuck);
    memset(&g_stuckMatch, 0, sizeof g_stuckMatch);
    memset(&g_stuckMin, 0, sizeof g_stuckMin);
    s_lastSummary = now;
  }
  if (s_last && now - s_last < STUCK_SAMPLE_MS)
    return;
  s_last = now;
  // Not once the match is over: the bots' ships then get positions of 1e8 and
  // more (139 of 853 hosts on 2026-12-26, never before the result), which
  // logged about 1,600 false "stuck" lines and spoilt the numbers.
  uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
  if (gs && IsReadable(gs + OFF_GS_MATCH_OVER, 1) && gs[OFF_GS_MATCH_OVER])
    return;
  __try {
    void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
    FUObjectArrayMin *arr = GObjects();
    if (!npcCls || !arr || !arr->Objects)
      return;
    for (auto &t : g_stuck)
      t.seen = false;
    for (int i = 0; i < arr->NumElements; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class ||
          !ObjectIsA(o, npcCls))
        continue;
      uint8_t *ctrl = (uint8_t *)o;
      void *pawn = IsReadable(ctrl + OFF_CONTROLLER_PAWN, 8) ? *(void **)(ctrl + OFF_CONTROLLER_PAWN) : nullptr;
      float p[3];
      if (!pawn || !ActorLocation(pawn, p))
        continue;
      StuckTrack *t = nullptr;
      for (auto &x : g_stuck)
        if (x.pawn == pawn) {
          t = &x;
          break;
        }
      if (!t)
        for (auto &x : g_stuck)
          if (!x.pawn) {
            memset(&x, 0, sizeof x);
            x.pawn = pawn;
            x.firstSeen = now;
            x.cls = PawnClassIndex(ClassNameOf(pawn));
            t = &x;
            break;
          }
      if (!t)
        continue;
      t->seen = true;
      memmove(t->pos[1], t->pos[0], sizeof(float) * 3 * (STUCK_WINDOW - 1));
      memcpy(t->pos[0], p, sizeof p);
      if (t->count < STUCK_WINDOW)
        ++t->count;
      if (t->cls >= 0)
        ++g_stuckMin.aliveSamples[t->cls];
      if (t->count < STUCK_WINDOW || now - t->firstSeen < 30000)
        continue;
      float *a = t->pos[STUCK_WINDOW - 1], dx = p[0] - a[0], dy = p[1] - a[1], dz = p[2] - a[2];
      bool still = dx * dx + dy * dy + dz * dz < STUCK_MIN_MOVE * STUCK_MIN_MOVE;
      if (still && t->cls >= 0)
        ++g_stuckMin.stuckSamples[t->cls];
      if (still && !t->stuck) {
        t->stuck = true;
        t->stuckSince = now;
        ++g_stuckMin.episodes;
        Logf("bot stuck: %s (controller %s) at %.0f %.0f %.0f -- moved %.0f in 20 s", ClassNameOf(pawn), ClassNameOf(ctrl),
             p[0], p[1], p[2], sqrtf(dx * dx + dy * dy + dz * dz));
      } else if (!still && t->stuck) {
        t->stuck = false;
        Logf("bot stuck: %s moving again after %lu s (at %.0f %.0f %.0f)", ClassNameOf(pawn),
             (unsigned long)((now - t->stuckSince) / 1000 + 20), p[0], p[1], p[2]);
      }
    }
    for (auto &t : g_stuck)
      if (t.pawn && !t.seen) {
        if (t.stuck)
          Logf("bot stuck: pawn %p gone after %lu s stuck (destroyed or respawned)", t.pawn,
               (unsigned long)((now - t.stuckSince) / 1000 + 20));
        memset(&t, 0, sizeof t);
      }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("bot stuck: EXCEPTION 0x%08X while sampling; trying again at the next one", GetExceptionCode());
  }
  if (now - s_lastSummary >= 60000) {
    s_lastSummary = now;
    auto &m = g_stuckMin, &t = g_stuckMatch;
    int alive = 0, stuck = 0;
    for (int c = 0; c < 5; ++c) {
      t.aliveSamples[c] += m.aliveSamples[c], t.stuckSamples[c] += m.stuckSamples[c];
      alive += m.aliveSamples[c], stuck += m.stuckSamples[c];
    }
    t.episodes += m.episodes;
    if (alive)
      Logf("bot movement: last minute %d bot samples, %d stuck (%.0f%%) -- Dreadnought %d/%d, Corvette %d/%d, Artillery %d/%d, "
           "Tactical %d/%d, Destroyer %d/%d stuck/alive; new episodes %d (match %d)",
           alive, stuck, 100.0 * stuck / alive, m.stuckSamples[0], m.aliveSamples[0], m.stuckSamples[1], m.aliveSamples[1],
           m.stuckSamples[2], m.aliveSamples[2], m.stuckSamples[3], m.aliveSamples[3], m.stuckSamples[4],
           m.aliveSamples[4], m.episodes, t.episodes);
    memset(&m, 0, sizeof m);
  }
}

// ---------------------------------------------------------------------------
// Focus fire (phase 4 of the bot work, 2026-12-16; the modes of BotAiMode).
//
// The game steers a bot's guns with AYNPCAIController::SetFavorWeaponFireAtPawn
// (exec "SetFavorWeaponFireAtPawn", body 0x29BD60(ctrl, pawn, reset): writes
// m_weaponFavorTarget +0xAE0, and with reset sets +0x9DC = -1 to retarget at
// once); 64 of the cooked controller blueprints call it, the standard TDM bots
// among them. Where the game READS it was not found (no other code addresses
// +0xAE0 directly), so whether it changes what a bot shoots is for a played
// match to show.
//
// Every 2 s, per team: an enemy ship (player or bot) below 35% hull that at
// least two of the team's bots are within 30,000 units of becomes their
// favoured target -- finishing a damaged ship instead of spreading fire. Bots
// further away, and every bot once the target is dead, healed or out of range,
// get back what they had (cleared only if the favour is still ours, so a
// blueprint's own choice is never overwritten twice). GUESS: 35% and 30,000.
//
// Ships only (EYShipClass 1-15): Onslaught's fighters, assault and command
// ships neither shoot along nor become the target, and a bot with an enemy
// command ship within the same range is left on it -- that is the objective.
#define RVA_SET_FAVOR_WEAPON_TARGET 0x29BD60 // 0x29BD60-0x29BDAD (ctrl, pawn, char reset)
#define OFF_CTRL_WEAPON_FAVOR 0xAE0
#define OFF_PAWN_HEALTH_COMPONENT 0x9A8
#define OFF_HEALTH_CURRENT 0x1D8
#define OFF_HEALTH_MAX 0x1E0
#define FOCUS_HEALTH 0.35f
#define FOCUS_RANGE 30000.0f
typedef void(__fastcall *tSetFavorWeapon)(void *ctrl, void *pawn, char reset);
static struct {
  void *ctrl, *target;
} g_focusSet[256];
static void *g_focusGm = nullptr, *g_focusTarget[3];
static int g_focusDecisions = 0;

static bool PawnHealth(void *pawn, float *frac) {
  uint8_t *hc = IsReadable((uint8_t *)pawn + OFF_PAWN_HEALTH_COMPONENT, 8)
                    ? *(uint8_t **)((uint8_t *)pawn + OFF_PAWN_HEALTH_COMPONENT) : nullptr;
  if (!hc || !IsReadable(hc + OFF_HEALTH_MAX, 4))
    return false;
  float cur = *(float *)(hc + OFF_HEALTH_CURRENT), max = *(float *)(hc + OFF_HEALTH_MAX);
  if (!(max > 0.0f) || cur <= 0.0f)
    return false;
  *frac = cur / max;
  return true;
}

static void FocusFireTick(uint8_t *gm) {
  static DWORD s_last = 0;
  DWORD now = GetTickCount();
  if (s_last && now - s_last < 2000)
    return;
  s_last = now;
  if (g_focusGm != gm) {
    g_focusGm = gm;
    memset(g_focusSet, 0, sizeof g_focusSet);
    memset(g_focusTarget, 0, sizeof g_focusTarget);
    g_focusDecisions = 0;
  }
  __try {
    uint8_t *gs = IsReadable(gm + OFF_GM_GAMESTATE, 8) ? *(uint8_t **)(gm + OFF_GM_GAMESTATE) : nullptr;
    int type = gs && IsReadable(gs + OFF_GS_GAME_MODE_TYPE, 1) ? gs[OFF_GS_GAME_MODE_TYPE] : -1;
    if (!BotAiMode(type))
      return;
    void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
    FUObjectArrayMin *arr = GObjects();
    if (!npcCls || !arr || !arr->Objects)
      return;
    // The engine's PlayerController class, found once by name among the
    // classes; after that only pointer comparisons.
    static void *s_pcClass = nullptr;
    if (!s_pcClass) {
      UObjectMin *uclass = ResolveUClassClass();
      for (int i = 0; i < arr->NumElements && uclass && !s_pcClass; ++i) {
        UObjectMin *o = arr->Objects[i].Object;
        if (o && o->Class == uclass) {
          const char *nm = NameText(o->Name);
          if (nm && !strcmp(nm, "PlayerController"))
            s_pcClass = o;
        }
      }
      if (!s_pcClass)
        return;
    }
    // Every ship: bots through their controllers, players through theirs.
    struct Ship {
      void *pawn, *ctrl; // ctrl only for bots
      int team;
      float pos[3], health;
    } ships[96], command[8];
    int n = 0, commands = 0;
    for (int i = 0; i < arr->NumElements && n < 96; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class)
        continue;
      bool bot = ObjectIsA(o, npcCls);
      if (!bot && !ObjectIsA(o, s_pcClass))
        continue;
      void *pawn = IsReadable((uint8_t *)o + OFF_CONTROLLER_PAWN, 8) ? *(void **)((uint8_t *)o + OFF_CONTROLLER_PAWN) : nullptr;
      Ship &sh = ships[n];
      if (!pawn || !ActorLocation(pawn, sh.pos) || !PawnHealth(pawn, &sh.health) || !(sh.team = ShipTeam(pawn)))
        continue;
      int shipClass = IsReadable((uint8_t *)pawn + OFF_PAWN_SHIP_CLASS, 1) ? ((uint8_t *)pawn)[OFF_PAWN_SHIP_CLASS] : 0;
      if (shipClass == 0x1D && commands < 8) // YSC_AI_CREEP_LARGE, Onslaught's command ship
        command[commands++] = sh;
      if (ShipClassIndex(shipClass) < 0)
        continue;
      sh.pawn = pawn;
      sh.ctrl = bot ? o : nullptr;
      ++n;
    }
    tSetFavorWeapon setFavor = (tSetFavorWeapon)(g_base + RVA_SET_FAVOR_WEAPON_TARGET);
    auto inRange = [&](const Ship &a, const Ship &b) {
      float dx = a.pos[0] - b.pos[0], dy = a.pos[1] - b.pos[1], dz = a.pos[2] - b.pos[2];
      return dx * dx + dy * dy + dz * dz < FOCUS_RANGE * FOCUS_RANGE;
    };
    auto onCommandShip = [&](const Ship &b) {
      for (int c = 0; c < commands; ++c)
        if (command[c].team != b.team && inRange(b, command[c]))
          return true;
      return false;
    };
    for (int team = 1; team <= 2; ++team) {
      int best = -1, bestCount = 0;
      for (int t = 0; t < n; ++t) {
        if (ships[t].team == team || ships[t].health >= FOCUS_HEALTH)
          continue;
        int count = 0;
        for (int b = 0; b < n; ++b)
          if (ships[b].ctrl && ships[b].team == team && inRange(ships[b], ships[t]) && !onCommandShip(ships[b]))
            ++count;
        if (count >= 2 && (count > bestCount || (count == bestCount && ships[t].health < ships[best].health)))
          best = t, bestCount = count;
      }
      void *target = best >= 0 ? ships[best].pawn : nullptr;
      if (target != g_focusTarget[team]) {
        g_focusTarget[team] = target;
        if (target) {
          ++g_focusDecisions;
          Logf("focus fire: team %d -> %s (%s, %.0f%% hull), %d bots in range (decision %d)", team, ClassNameOf(target),
               ships[best].ctrl ? "bot" : "player", ships[best].health * 100.0f, bestCount, g_focusDecisions);
        }
      }
      for (int b = 0; b < n; ++b) {
        if (!ships[b].ctrl || ships[b].team != team)
          continue;
        void *want = target && inRange(ships[b], ships[best]) && !onCommandShip(ships[b]) ? target : nullptr;
        int slot = -1, free = -1;
        for (int k = 0; k < 256; ++k) {
          if (g_focusSet[k].ctrl == ships[b].ctrl)
            slot = k;
          else if (free < 0 && !g_focusSet[k].ctrl)
            free = k;
        }
        void *had = slot >= 0 ? g_focusSet[slot].target : nullptr;
        if (want == had)
          continue;
        if (want) {
          setFavor(ships[b].ctrl, want, 1);
          if (slot < 0)
            slot = free;
          if (slot >= 0)
            g_focusSet[slot].ctrl = ships[b].ctrl, g_focusSet[slot].target = want;
        } else if (slot >= 0) {
          // Release only our own favour: the blueprint may have set another.
          UObjectMin *cur = WeakObject((int32_t *)((uint8_t *)ships[b].ctrl + OFF_CTRL_WEAPON_FAVOR));
          if (cur == (UObjectMin *)had)
            setFavor(ships[b].ctrl, nullptr, 0);
          g_focusSet[slot].ctrl = g_focusSet[slot].target = nullptr;
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("focus fire: EXCEPTION 0x%08X; trying again at the next check", GetExceptionCode());
  }
}

// ---------------------------------------------------------------------------
// Quick comms to bots (2026-12-20, operator: "make the ai/npc react to player
// communications through the quick coms menu").
//
// The game already routes them (verified in the exe): the player's
// ServerSendShortCommand (exec thunk 0x773000 -> PC vtable +0xFB8 = 0x592990)
// marks an enemy target (0x5A2010), sends ClientSendShortCommand to every
// human teammate, and calls the combat scene manager's SendTeamShortCommand
// (0x262B70) with priority 1, desiredComplyCount 1 and 60 s. That asks every
// bot of the team (controller vtable +0x758, QueryShortCommandEvent: can it
// comply, how well), sorts them by that efficiency and gives the command to the
// best desiredComplyCount (ProcessShortCommandEvent, for the duration). All 14
// standard TDM behaviour controllers implement both events
// (VH_STD_*_Behavior_YAICtrl_BP); its own log lines are below our hosts'
// level, so whether bots answered on our servers was never seen.
//
// This logs every call (command, target, team, the bots that took it) and
// lets more of the best bots answer team commands -- the game's own choice of
// WHICH bots and for how long stays. GUESS: the counts (kComplyCount).
// EYUIShortCommands: 0 PointAtTarget, 1 AttackTarget, 2 NeedBackup,
// 3 FollowMe, 4 NeedRepair, 5 ReGroup, 6 DestroyTarget, 7 Thanks.
#define RVA_SEND_TEAM_SHORT_COMMAND 0x262B70 // 0x262B70-0x262B8E (+ chunks), YAICombatSceneManager::SendTeamShortCommand
typedef void *(__fastcall *tSendTeamShortCommand)(void *mgr, void *out, void *commander, int cmd, void *target, int team,
                                                    int priority, int complyCount, float duration);
static tSendTeamShortCommand g_origSendTeamShortCommand = nullptr;
static const char *const kShortCommandName[8] = {"PointAtTarget", "AttackTarget", "NeedBackup", "FollowMe",
                                                 "NeedRepair",    "ReGroup",      "DestroyTarget", "Thanks"};
static const int kComplyCount[8] = {2, 3, 2, 2, 1, 3, 3, 1};

static void *__fastcall HookSendTeamShortCommand(void *mgr, void *out, void *commander, int cmd, void *target, int team,
                                                 int priority, int complyCount, float duration) {
  int c = cmd & 0xff, want = complyCount;
  if (c < 8 && kComplyCount[c] > want)
    want = kComplyCount[c];
  void *r = g_origSendTeamShortCommand(mgr, out, commander, cmd, target, team, priority, want, duration);
  // Nobody took it: ask again as a command the bots do follow (operator
  // 2026-12-21). Measured on 316 quick comms (12-21 07:47..19:48): bots took
  // PointAtTarget 0 of 79 times and NeedBackup 7 of 26, but AttackTarget 86%
  // and FollowMe 98% -- so a ping on an enemy becomes AttackTarget on it, a
  // call for backup becomes FollowMe. Only when the game's own answer was
  // nobody, so a bot that would follow the original still does. Into a fresh
  // result array, moved into the caller's when that one is empty (the caller,
  // 0x592990, only frees it). GUESS: that these are what players mean.
  __try {
    int got = out && IsReadable((uint8_t *)out + 8, 4) ? *(int32_t *)((uint8_t *)out + 8) : -1;
    int alt = -1, altWant = 0;
    if (got == 0 && c == 0 && target && ShipTeam(target) && ShipTeam(target) != (team & 0xff))
      alt = 1, altWant = kComplyCount[1]; // PointAtTarget on an enemy -> AttackTarget
    else if (got == 0 && c == 2)
      alt = 3, altWant = kComplyCount[3]; // NeedBackup -> FollowMe
    if (alt >= 0 && *(void **)out == nullptr) {
      uint8_t tmp[16] = {};
      g_origSendTeamShortCommand(mgr, tmp, commander, alt, target, team, priority, altWant, duration);
      memcpy(out, tmp, sizeof tmp);
      Logf("quick comm: team %d %s found no bot -> sent as %s: %d bot(s)", team & 0xff, kShortCommandName[c],
           kShortCommandName[alt], *(int32_t *)(tmp + 8));
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  __try {
    int n = out && IsReadable((uint8_t *)out + 8, 4) ? *(int32_t *)((uint8_t *)out + 8) : -1;
    void **ctrls = n > 0 ? *(void ***)out : nullptr;
    char who[256] = "";
    for (int i = 0; ctrls && i < n && i < 4 && IsReadable(ctrls, (size_t)n * 8); ++i) {
      void *pawn = ctrls[i] && IsReadable((uint8_t *)ctrls[i] + OFF_CONTROLLER_PAWN, 8)
                       ? *(void **)((uint8_t *)ctrls[i] + OFF_CONTROLLER_PAWN) : nullptr;
      size_t l = strlen(who);
      _snprintf_s(who + l, sizeof who - l, _TRUNCATE, "%s%s", i ? ", " : "", pawn ? ClassNameOf(pawn) : ClassNameOf(ctrls[i]));
    }
    Logf("quick comm: team %d %s (target %s) -> %d bot(s) comply (asked for %d, game's own %d, %.0f s)%s%s", team & 0xff,
         c < 8 ? kShortCommandName[c] : "?", target ? ClassNameOf(target) : "none", n, want, complyCount, duration,
         n > 0 ? ": " : "", who);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return r;
}

// ---------------------------------------------------------------------------
// Cloak diagnostic (2026-12-21, operator: "the bots are not respecting the
// cloak skill and will still perfectly track and hit you; missiles and
// rockets are still tracking if you are cloaked").
//
// A ship's cloak is a UYCloakingComponent (SDK): owner pawn TWeakObjectPtr
// +0x100, state +0x108 (GetCloakingState's exec thunk 0x74EE00 reads exactly
// that byte; EYShipCloakingState 0 DECLOAKED, 1 CLOAKING, 2 CLOAKED,
// 3 DECLOAKING). The bots' perception has a whole cloak model
// (AYPawnAIController m_perceptCloakChance*, m_forgetCloak*; NPC controller
// m_shootCloakOffset; GetPerceptedEnemies(..., includeCloaked)), all reading
// that state on the server. This only logs each change of it on the battle
// server, per ship, to tell "the server never sees the cloak" from "it does
// and the bots ignore it". Measurement only.
static const char *const kCloakState[5] = {"visible", "cloaking", "CLOAKED", "decloaking", "?"};
static struct {
  void *comp;
  uint8_t state;
  void *pawn;           // the component's owner, for CloakedHit
  DWORD cloakedSince;   // GetTickCount when the state became CLOAKED, 0 otherwise
} g_cloakSeen[128];

// A hit on a player ship whose cloak is CLOAKED at that moment (read live from
// its component): who hit it and with what. Called from HookPawnTakeDamage
// BEFORE the damage is applied (damage can break a cloak). Measurement only;
// the first 60 per match are logged, the rest counted.
static int g_cloakedHits = 0;
static void CloakedHit(void *pawn, float damage, void *instigator, void *causer) {
  __try {
    for (auto &c : g_cloakSeen) {
      if (!c.comp || c.pawn != pawn || !IsReadable((uint8_t *)c.comp + 0x108, 1))
        continue;
      if (((uint8_t *)c.comp)[0x108] != 2 || !IsHumanShip((uint8_t *)pawn))
        return;
      DWORD cloakedMs = c.cloakedSince ? GetTickCount() - c.cloakedSince : 0;
      void *shooter = instigator && IsReadable((uint8_t *)instigator + OFF_CONTROLLER_PAWN, 8)
                          ? *(void **)((uint8_t *)instigator + OFF_CONTROLLER_PAWN) : nullptr;
      if (++g_cloakedHits <= 60 || g_cloakedHits % 50 == 0)
        Logf("cloak: %s hit WHILE CLOAKED (%.1f s into it, +-1 s) by %s (%s) with %s for %.0f (hit %d this match)",
             ClassNameOf(pawn), cloakedMs / 1000.0, shooter ? ClassNameOf(shooter) : "?",
             shooter && IsHumanShip((uint8_t *)shooter) ? "player" : "bot", causer ? ClassNameOf(causer) : "?", damage,
             g_cloakedHits);
      return;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

static void *g_cloakGm = nullptr;

// Cloak breaks missile locks (2026-12-21, operator: "missiles and rockets are
// still tracking if you are cloaked"). Measured: 16 of 23 hits on CLOAKED
// players were bot missiles (WP_YProjectileMissile). A homing missile
// (AYProjectileMissile, SDK) keeps its target in m_target (+0x7A8,
// TWeakObjectPtr<AYPawn>) and steers to it; no code found that drops it for a
// cloaked target. So every second each missile whose target is a ship whose
// cloak is CLOAKED loses it (weak pointer cleared to INDEX_NONE / 0): it flies
// on toward m_targetLocation (+0x7B8), the last place it aimed at. GUESS: that
// the original server did this; the cloak's purpose says so.
#define OFF_MISSILE_TARGET 0x7A8
static void CloakBreaksMissileLocks(FUObjectArrayMin *arr) {
  static void *s_missileCls = nullptr;
  static int s_broken = 0;
  bool anyCloaked = false;
  for (auto &c : g_cloakSeen)
    if (c.comp && c.pawn && IsReadable((uint8_t *)c.comp + 0x108, 1) && ((uint8_t *)c.comp)[0x108] == 2)
      anyCloaked = true;
  if (!anyCloaked)
    return;
  if (!s_missileCls) {
    UObjectMin *uclass = ResolveUClassClass();
    for (int i = 0; i < arr->NumElements && uclass && !s_missileCls; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      if (o && o->Class == uclass) {
        const char *nm = NameText(o->Name);
        if (nm && !strcmp(nm, "YProjectileMissile"))
          s_missileCls = o;
      }
    }
    if (!s_missileCls)
      return;
  }
  for (int i = 0; i < arr->NumElements; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class ||
        !ObjectIsA(o, s_missileCls) || !IsReadable((uint8_t *)o + OFF_MISSILE_TARGET, 8))
      continue;
    int32_t *weak = (int32_t *)((uint8_t *)o + OFF_MISSILE_TARGET);
    UObjectMin *target = WeakObject(weak);
    if (!target)
      continue;
    for (auto &c : g_cloakSeen) {
      if (c.pawn != target || !c.comp || !IsReadable((uint8_t *)c.comp + 0x108, 1) || ((uint8_t *)c.comp)[0x108] != 2)
        continue;
      weak[0] = -1, weak[1] = 0;
      if (++s_broken <= 30 || s_broken % 50 == 0)
        Logf("cloak: %s lost its lock on cloaked %s (%d this match)", ClassNameOf(o), ClassNameOf(target), s_broken);
      break;
    }
  }
}

// The bots' cloak perception (AYPawnAIController +0x4C8..+0x4F8, SDK), read
// once per match from a live bot controller: whether they are built to see
// cloaked ships. Only the Onslaught command ships set them in their
// blueprints (all 0); every other bot has the native defaults.
static void CloakPerceptionValuesOnce(FUObjectArrayMin *arr) {
  static void *s_gmSeen = nullptr;
  if (s_gmSeen == g_cloakGm)
    return;
  void *npcCls = *(void **)(g_base + OFF_CLASSPTR_NPC_AI_CONTROLLER);
  for (int i = 0; i < arr->NumElements && npcCls; ++i) {
    UObjectMin *o = arr->Objects[i].Object;
    if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class || !ObjectIsA(o, npcCls) ||
        !IsReadable((uint8_t *)o + 0x4FC, 4))
      continue;
    float *f = (float *)((uint8_t *)o + 0x4C8);
    Logf("cloak: bot perception (%s): percept base %.2f bonusMaxDist %.0f dist %.2f fire %.2f noFire %.2f front30 %.2f "
         "behaviorTgt %.2f weaponTgt %.2f | forget base %.2f startDist %.0f dist %.2f behaviorTgt %.2f weaponTgt %.2f",
         ClassNameOf(o), f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12]);
    s_gmSeen = g_cloakGm;
    return;
  }
}

static void CloakDiagTick(uint8_t *gm) {
  static DWORD s_last = 0;
  static void *s_gm = nullptr, *s_cls = nullptr;
  DWORD now = GetTickCount();
  if (s_last && now - s_last < 1000)
    return;
  s_last = now;
  if (s_gm != gm) {
    s_gm = gm;
    g_cloakGm = gm;
    memset(g_cloakSeen, 0, sizeof g_cloakSeen);
    g_cloakedHits = 0;
  }
  __try {
    FUObjectArrayMin *arr = GObjects();
    if (!arr || !arr->Objects)
      return;
    if (!s_cls) {
      UObjectMin *uclass = ResolveUClassClass();
      for (int i = 0; i < arr->NumElements && uclass && !s_cls; ++i) {
        UObjectMin *o = arr->Objects[i].Object;
        if (o && o->Class == uclass) {
          const char *nm = NameText(o->Name);
          if (nm && !strcmp(nm, "YCloakingComponent"))
            s_cls = o;
        }
      }
      if (!s_cls)
        return;
    }
    for (int i = 0; i < arr->NumElements; ++i) {
      UObjectMin *o = arr->Objects[i].Object;
      if (!o || (o->Flags & RF_CDO_OR_ARCHETYPE) || (arr->Objects[i].Flags & OBJ_DEAD) || !o->Class ||
          !ObjectIsA(o, s_cls) || !IsReadable((uint8_t *)o + 0x108, 1))
        continue;
      uint8_t st = ((uint8_t *)o)[0x108];
      int slot = -1, free = -1;
      for (int k = 0; k < 128; ++k) {
        if (g_cloakSeen[k].comp == o) {
          slot = k;
          break;
        }
        if (free < 0 && !g_cloakSeen[k].comp)
          free = k;
      }
      if (slot < 0) {
        if (free < 0)
          continue;
        slot = free;
        g_cloakSeen[slot].comp = o;
        g_cloakSeen[slot].state = st;
        g_cloakSeen[slot].pawn = WeakObject((int32_t *)((uint8_t *)o + 0x100));
        if (st == 0)
          continue; // the usual start: visible
      } else if (g_cloakSeen[slot].state == st) {
        continue;
      }
      UObjectMin *pawn = WeakObject((int32_t *)((uint8_t *)o + 0x100));
      g_cloakSeen[slot].pawn = pawn;
      g_cloakSeen[slot].cloakedSince = st == 2 ? now : 0;
      Logf("cloak: %s (%s, team %d) %s -> %s", pawn ? ClassNameOf(pawn) : "?",
           pawn ? (IsHumanShip((uint8_t *)pawn) ? "player" : "bot") : "?", pawn ? ShipTeam(pawn) : 0,
           kCloakState[g_cloakSeen[slot].state < 4 ? g_cloakSeen[slot].state : 4], kCloakState[st < 4 ? st : 4]);
      g_cloakSeen[slot].state = st;
    }
    CloakBreaksMissileLocks(arr);
    CloakPerceptionValuesOnce(arr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("cloak: EXCEPTION 0x%08X; trying again at the next check", GetExceptionCode());
  }
}

static void InstallSwitchedHook(const char *what, uintptr_t rva, void *detour,
                                void **orig) {
  void *target = (void *)(g_base + rva);
  if (MH_CreateHook(target, detour, (LPVOID *)orig) != MH_OK ||
      MH_EnableHook(target) != MH_OK)
    Logf("%s: FAILED to hook RVA 0x%X (%p)", what, (unsigned)rva, target);
  else
    Logf("installed: %s hooked at RVA 0x%X (%p)", what, (unsigned)rva, target);
}

// ---------------------------------------------------------------------------
// The Missile Repeater's split (2026-12-27)
//
// Player report: the module's missiles vanish at the split, no small missiles.
// At the split the game spawns a launcher (AYTurretActor, row
// AB_AS_Pri_Missile_Repeater_Actor*: m_lifeTime 0.25 s) that fires the small
// ones once its target search 0x272490 (.pdata 0x272490-0x272560 plus chunks;
// only caller the turret tick 0x26A8B0) answers a target. One call looks at
// ONE entry of the combat scene manager's ship list, which holds both teams.
// A normal turret lives 20-50 s and has the time. This one starts looking
// 0.13 s after the split (measured) and is gone at 0.25 s: 4-5 ships of 16 at
// the 30 updates per second a host ran from 2026-12-23, 8 at 60.
//
// Measured on smoke hosts: at 30 updates/s 4 of 24 launchers fired, at 60
// about half.
//
// So a launcher that lives under a second repeats the game's own search within
// the update until it answers a target or every entry had its turn. Range,
// line of sight, team and the missile's own target stay the game's checks, and
// the first ship that passes them is still the one fired at.
#define RVA_TURRET_FIND_TARGET 0x272490
#define OFF_TURRET_LIFETIME 0x3E0      // AYDeployableActor::m_lifeTime
#define OFF_TURRET_TARGET 0x4A0        // weak pointer: the target it has now
#define OFF_TURRET_TARGET_TYPES 0x540  // TArray<EYTargetShipType>
typedef void *(__fastcall *tTurretFindTarget)(uint8_t *turret);
static tTurretFindTarget g_origTurretFindTarget = nullptr;

static void *__fastcall HookTurretFindTarget(uint8_t *turret) {
  void *target = g_origTurretFindTarget(turret);
  if (target)
    return target;
  int looks = 1;
  __try {
    float life = *(float *)(turret + OFF_TURRET_LIFETIME);
    if (!(life > 0.0f && life < 1.0f) || WeakObject((int32_t *)(turret + OFF_TURRET_TARGET)))
      return nullptr;
    uint8_t *scene = (uint8_t *)((tGetSceneManager)(g_base + RVA_COMBAT_SCENE_MANAGER))();
    if (!scene)
      return nullptr;
    int most = 0; // the longest of the scene manager's three target lists
    for (int off = 0x450; off <= 0x470; off += 0x10)
      if (*(int32_t *)(scene + off) > most)
        most = *(int32_t *)(scene + off);
    int all = most * *(int32_t *)(turret + OFF_TURRET_TARGET_TYPES + 8);
    if (all > 512)
      all = 512;
    for (; looks < all && !target; ++looks)
      target = g_origTurretFindTarget(turret);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("missile split: EXCEPTION 0x%08X in the launcher's target search", GetExceptionCode());
    return nullptr;
  }
  static int s_found = 0;
  if (target && (++s_found <= 5 || s_found % 100 == 0))
    Logf("missile split: %s found %s after %d looks in one update (%d so far)", ClassNameOf(turret),
         ClassNameOf(target), looks, s_found);
  return target;
}

// ---------------------------------------------------------------------------
// Ship clicks as they arrive (2026-12-27)
//
// Players report they cannot select a ship; this host then only saw "picked no
// ship", which does not say whether the click never came or was dropped here.
// ServerPlayerClickedShipLoadout's exec thunk (0x7722C0) calls the
// controller's virtual +0xEE8 = 0x592200, a jmp to 0x58AC90
// (.pdata 0x58AC90-0x58AD66; verified in the exe), so this hook sees every
// click. 0x58AC90 drops one without a word when the controller has no loadout
// manager, when the loadout is not found, or when the player's fleet does not
// hold it (0x593980). Only logs; the game's own handling is unchanged.
//
// The client side, for reading the log: its HUD (0x54DCD0) sends nothing when
// the clicked id equals the last one it handled (+0x818) or its own loadout
// manager does not have the loadout.
#define RVA_PLAYER_CLICKED_SHIP 0x58AC90
typedef void(__fastcall *tPlayerClickedShip)(void *pc, void *id);
static tPlayerClickedShip g_origPlayerClickedShip = nullptr;

struct ShipClicks {
  char pid[80];
  int n;
};
static ShipClicks g_shipClicks[128]; // by pid, so a reused controller address is no problem

static ShipClicks *ShipClicksFor(const char *pid, bool add) {
  for (ShipClicks &c : g_shipClicks) {
    if (strcmp(c.pid, pid) == 0)
      return &c;
    if (!c.pid[0]) { // slots fill in order and are never freed
      if (!add)
        return nullptr;
      strncpy_s(c.pid, sizeof(c.pid), pid, _TRUNCATE);
      return &c;
    }
  }
  return nullptr;
}

static int ShipClickCount(const char *pid) {
  ShipClicks *c = ShipClicksFor(pid, false);
  return c ? c->n : 0;
}

static void __fastcall HookPlayerClickedShip(void *pc, void *id) {
  char pid[80], want[256];
  int n = 0;
  bool log = false;
  __try {
    if (pc && id && IsReadable(id, sizeof(FNameMin)) && PlayerPIDForController((uint8_t *)pc, pid, sizeof(pid))) {
      const char *t = NameText(*(FNameMin *)id);
      strncpy_s(want, sizeof(want), t ? t : "?", _TRUNCATE);
      ShipClicks *c = ShipClicksFor(pid, true);
      n = c ? ++c->n : 0;
      log = n <= 20 || n % 50 == 0; // someone clicking on and on must not fill the log
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    log = false;
  }
  g_origPlayerClickedShip(pc, id);
  if (!log)
    return;
  __try {
    uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pc);
    const char *res = "NOT taken: no loadout manager";
    if (mgr && IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8)) {
      uint8_t *lo = *(uint8_t **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
      if (lo && IsReadable(lo + 0xB0, 8) && *(uint64_t *)(lo + 0xB0) == *(uint64_t *)id)
        res = "active";
      else if (!g_origFindLoadoutByID(mgr, (void **)id, 0))
        res = "NOT taken: loadout not found";
      else
        res = lo ? "NOT taken: another ship stays active" : "NOT taken: no ship active";
    }
    Logf("ship click: %s clicked %s (click %d) -> %s", pid, want, n, res);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ship click: %s clicked %s (click %d) -> EXCEPTION reading the result", pid, want, n);
  }
}

// ---------------------------------------------------------------------------
// The flagship when a player picked no ship (2026-11-08)
//
// Operator 2026-11-08: a player joined a Legendary TDM, picked no ship in
// orbit and had a black screen until he left -- "normally the flagship
// should be auto picked when you don't pick a ship". The game does that: the
// spawn-loadout lookup 0x370970 (.pdata 0x370970-0x370A1D; its only callers
// are the spawn paths 0x3827D0 and 0x382870 that feed SpawnDefaultPawn),
// finding no active loadout on the player's loadout manager
// (*(PC+0x958)+0x28, active +0x208), takes the flagship id from the fleet
// object *(PC+0x958) ([+0x40]+0xAB0 -> +0x2B8, else +0x118; 0x345420),
// looks it up in that object's fleet ship list (+0x30, 0x50-byte entries,
// id at +0x20; 0x346240) and activates it (ActivateLoadout 0x336C90). A
// battle server never logs the player in, so that list is empty: the host
// logged "SpawnDefaultPawn: Active Loadout not found. Can't spawn" and "no
// pawn selected in orbit", and the player stayed in orbit (host log
// battle-20261108-222423: 7 such hosts that day).
//
// So: when the game's lookup answers nothing for a connected player, ask
// mmogbrain for the flagship of this match's fleet (GET /battle/loadout?
// pid=&flagship=1&match=<-MatchID>), register it the way a picked ship is
// registered (RegisterPlayerLoadout), activate it, and return it. The game's
// own answer always wins; nothing changes for a player who picked a ship.
// ---------------------------------------------------------------------------

#define RVA_SPAWN_LOADOUT_LOOKUP 0x370970
typedef void *(__fastcall *tSpawnLoadoutLookup)(void *gameMode, void *pc);
static tSpawnLoadoutLookup g_origSpawnLoadoutLookup = nullptr;

static void *__fastcall HookSpawnLoadoutLookup(void *gameMode, void *pc) {
  void *lo = g_origSpawnLoadoutLookup(gameMode, pc);
  if (lo || !pc || !IsReadable(pc, sizeof(UObjectMin)) ||
      !ClassChainContains((UObjectMin *)pc, "PlayerController"))
    return lo; // bots (AI controllers) keep the game's answer
  char pid[80];
  if (!PlayerPIDForController((uint8_t *)pc, pid, sizeof(pid)))
    return lo; // the host's own local player, or no DNPID
  __try {
    uint8_t *mgr = (uint8_t *)HavocLoadoutManager(pc);
    if (!mgr || !IsReadable(mgr + OFF_LOADOUT_MGR_ACTIVE, 8)) {
      Logf("flagship: %s picked no ship, and has no loadout manager -- not spawned", pid);
      return lo;
    }
    char match[96], path[512], body[4096], idText[256];
    MatchIDFromCommandLine(match, sizeof(match));
    _snprintf_s(path, sizeof(path), _TRUNCATE, "/battle/loadout?pid=%s&flagship=1&match=%s", pid, match);
    if (!HttpGetLoopback(path, body, sizeof(body)) || !FieldValue(body, "id", idText, sizeof(idText)) ||
        !idText[0]) {
      Logf("flagship: %s picked no ship; mmogbrain has no flagship for match %s -- not spawned", pid, match);
      return lo;
    }
    static wchar_t idW[256];
    MultiByteToWideChar(CP_UTF8, 0, idText, -1, idW, 256);
    FNameMin id = {};
    ((tFNameCtor)(g_base + RVA_FNAME_CTOR_WIDE))(&id, idW, 1 /* FNAME_Add */);
    void *found = g_origFindLoadoutByID(mgr, (void **)&id, 0);
    if (!found && RegisterPlayerLoadout(mgr, (void **)&id, idText))
      found = g_origFindLoadoutByID(mgr, (void **)&id, 0);
    if (!found) {
      Logf("flagship: %s picked no ship; flagship %s could not be registered -- not spawned", pid, idText);
      return lo;
    }
    ((tActivateLoadout)(g_base + RVA_ACTIVATE_LOADOUT))(mgr, found, 1);
    lo = *(void **)(mgr + OFF_LOADOUT_MGR_ACTIVE);
    Logf("flagship: %s picked no ship -> flagship %s %s (ship clicks received: %d)", pid, idText,
         lo == found ? "activated" : (lo ? "NOT activated (another loadout is active)" : "NOT activated"),
         ShipClickCount(pid));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("flagship: EXCEPTION for %s -- not spawned", pid);
    return nullptr;
  }
  return lo;
}

// ---------------------------------------------------------------------------
// Balancing on the battle server (2026-11-07, issue #16 step 2; mmogbrain
// battle_tune.go).
//
// The host never logs in, so it never gets the tune reply. Its tune data comes
// from YTuneManager::LoadBackupDataTablesFromAssets (0x3C83D0): at map load it
// turns each cooked table into JSON text with UDataTable::GetTableAsJSON
// (0x18F69C0, FString *(UDataTable *, FString *out, uint8 flags), returns out),
// parses that and keeps it as the tune slots the client's reply fills
// (weapons +0xD0, ...; verified in the decompile). This hook asks mmogbrain
// (GET /battle/tune) once for the live balancing version and writes its values
// into the weapons, projectile and officer tables' JSON before the game parses
// it -- rows by their "Name", fields by key -- so this host runs the same
// version as a client that got it. "version none": the game's own values.
#define RVA_GET_TABLE_AS_JSON 0x18F69C0
typedef void *(__fastcall *tGetTableAsJSON)(void *table, void *out, uint8_t flags);
static tGetTableAsJSON g_origGetTableAsJSON = nullptr;

// value is on the heap: officer effects are scripts as text, up to 1,314
// characters in the game (SURVIVALINSTINCT.m_effects). Up to 2026-12-11 it was
// char[72] and a longer value was silently skipped. mmogbrain's editor takes
// up to tuneMaxTextLen (2000) characters; TUNE_MAX_VALUE leaves room.
#define TUNE_MAX_VALUE 4096
struct TuneChange {
  char table[48], row[96], field[64]; // longest table: DN_Feats_Havoc_Boosts_Dreadnought_OTS_DT (40)
  char *value;
  char kind; // n, b, s
  bool applied;
};
#define TUNE_MAX_CHANGES 2048
static TuneChange g_tune[TUNE_MAX_CHANGES];
static int g_tuneCount = -1; // -1: not fetched yet
static char g_tuneVersion[32];

static void TuneFetchOnce() {
  if (g_tuneCount >= 0)
    return;
  g_tuneCount = 0;
  strcpy_s(g_tuneVersion, sizeof g_tuneVersion, "none");
  static char buf[512 * 1024];
  const char *body = nullptr;
  int n = 0;
  if (!HttpGetLoopbackRaw("/battle/tune", buf, (int)sizeof buf, &body, &n) || n <= 0) {
    Logf("tune: GET /battle/tune failed; the game's own balancing values stay");
    return;
  }
  // Lines: "version\t<v>" then "table\trow\tfield\tkind\tvalue".
  const char *p = body, *end = body + n;
  while (p < end) {
    const char *eol = (const char *)memchr(p, '\n', (size_t)(end - p));
    if (!eol)
      eol = end;
    // Longer than a line can be (table + row + field + kind + value): too
    // long a line is dropped below, not cut.
    static char line[TUNE_MAX_VALUE + 256];
    if ((size_t)(eol - p) >= sizeof line) {
      p = eol + 1;
      continue;
    }
    size_t ll = (size_t)(eol - p);
    memcpy(line, p, ll);
    line[ll] = 0;
    p = eol + 1;
    char *f[5] = {};
    int nf = 0;
    for (char *c = line; nf < 5;) {
      f[nf++] = c;
      char *t = strchr(c, '\t');
      if (!t)
        break;
      *t = 0;
      c = t + 1;
    }
    if (nf == 2 && strcmp(f[0], "version") == 0) {
      strncpy_s(g_tuneVersion, sizeof g_tuneVersion, f[1], _TRUNCATE);
      continue;
    }
    if (nf != 5 || g_tuneCount >= TUNE_MAX_CHANGES || strlen(f[0]) >= 48 || strlen(f[1]) >= 96 ||
        strlen(f[2]) >= 64 || strlen(f[4]) >= TUNE_MAX_VALUE || (f[3][0] != 'n' && f[3][0] != 'b' && f[3][0] != 's'))
      continue;
    char *value = _strdup(f[4]);
    if (!value)
      continue;
    TuneChange &c = g_tune[g_tuneCount++];
    strcpy_s(c.table, sizeof c.table, f[0]);
    strcpy_s(c.row, sizeof c.row, f[1]);
    strcpy_s(c.field, sizeof c.field, f[2]);
    c.value = value;
    c.kind = f[3][0];
    c.applied = false;
  }
  Logf("tune: balancing version %s from mmogbrain, %d change(s)", g_tuneVersion, g_tuneCount);
}

static bool JsonWs(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; }

// Equal to the ASCII text a?
static bool WideIs(const wchar_t *w, const char *a) {
  for (; *a; ++a, ++w)
    if (*w != (wchar_t)(unsigned char)*a)
      return false;
  return true;
}

// The JSON row object whose "Name" is row: [*start, *end] (braces included).
static bool TuneFindRow(const wchar_t *s, int len, const char *row, int *start, int *end) {
  size_t rl = strlen(row);
  for (const wchar_t *k = wcsstr(s, L"\"Name\""); k; k = wcsstr(k + 6, L"\"Name\"")) {
    const wchar_t *q = k + 6;
    while (q < s + len && JsonWs(*q))
      ++q;
    if (q >= s + len || *q != L':')
      continue;
    ++q;
    while (q < s + len && JsonWs(*q))
      ++q;
    if (q >= s + len || *q != L'"' || q + 1 + rl >= s + len || !WideIs(q + 1, row) || q[1 + rl] != L'"')
      continue;
    const wchar_t *b = k;
    while (b > s && *b != L'{')
      --b;
    if (*b != L'{')
      return false;
    int depth = 0;
    bool str = false;
    for (const wchar_t *e = b; e < s + len; ++e) {
      if (str) {
        if (*e == L'\\')
          ++e;
        else if (*e == L'"')
          str = false;
        continue;
      }
      if (*e == L'"')
        str = true;
      else if (*e == L'{' || *e == L'[')
        ++depth;
      else if ((*e == L'}' || *e == L']') && --depth == 0) {
        *start = (int)(b - s);
        *end = (int)(e - s);
        return true;
      }
    }
    return false;
  }
  return false;
}

// The value of key field inside [rs, re]: [*vs, *ve).
static bool TuneFindValue(const wchar_t *s, int rs, int re, const char *field, int *vs, int *ve) {
  size_t fl = strlen(field);
  for (int i = rs; i + (int)fl + 2 <= re; ++i) {
    if (s[i] != L'"' || !WideIs(s + i + 1, field) || s[i + 1 + fl] != L'"')
      continue;
    int j = i + 2 + (int)fl;
    while (j < re && JsonWs(s[j]))
      ++j;
    if (j >= re || s[j] != L':')
      continue; // a value, not a key
    ++j;
    while (j < re && JsonWs(s[j]))
      ++j;
    int k = j;
    if (s[k] == L'"') {
      for (++k; k < re && s[k] != L'"'; ++k)
        if (s[k] == L'\\')
          ++k;
      ++k;
    } else {
      while (k < re && s[k] != L',' && s[k] != L'}' && s[k] != L']' && !JsonWs(s[k]))
        ++k;
    }
    if (k <= j)
      return false;
    *vs = j;
    *ve = k;
    return true;
  }
  return false;
}

typedef void(__fastcall *tFMemFreeTune)(void *p);
#define RVA_FMEMORY_FREE_TUNE 0xBFC9C0 // FMemory::Free, the same as RVA_FMEMORY_FREE

// Writes this table's changes into its JSON (an FString: data, num, max).
static void TunePatchTable(const char *table, uint8_t *fstr) {
  wchar_t *data = *(wchar_t **)fstr;
  int num = *(int32_t *)(fstr + 8);
  if (!data || num <= 1)
    return;
  int len = num - 1, total = 0, applied = 0;
  wchar_t *work = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(len + 1));
  if (!work)
    return;
  memcpy(work, data, sizeof(wchar_t) * (size_t)len);
  work[len] = 0;
  char missing[512];
  int ml = 0;
  missing[0] = 0;
  for (int i = 0; i < g_tuneCount; ++i) {
    TuneChange &c = g_tune[i];
    if (strcmp(c.table, table) != 0)
      continue;
    ++total;
    int rs, re, vs, ve;
    if (!TuneFindRow(work, len, c.row, &rs, &re) || !TuneFindValue(work, rs, re, c.field, &vs, &ve)) {
      if (ml < (int)sizeof missing - 100)
        ml += _snprintf_s(missing + ml, sizeof missing - ml, _TRUNCATE, " %s.%s", c.row, c.field);
      continue;
    }
    wchar_t *rep = (wchar_t *)malloc(sizeof(wchar_t) * (strlen(c.value) + 3));
    if (!rep)
      continue;
    int rlen = 0;
    if (c.kind == 's')
      rep[rlen++] = L'"';
    for (const char *a = c.value; *a; ++a)
      rep[rlen++] = (wchar_t)(unsigned char)*a;
    if (c.kind == 's')
      rep[rlen++] = L'"';
    int nlen = len - (ve - vs) + rlen;
    wchar_t *next = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(nlen + 1));
    if (!next) {
      free(rep);
      continue;
    }
    memcpy(next, work, sizeof(wchar_t) * (size_t)vs);
    memcpy(next + vs, rep, sizeof(wchar_t) * (size_t)rlen);
    free(rep);
    memcpy(next + vs + rlen, work + ve, sizeof(wchar_t) * (size_t)(len - ve));
    next[nlen] = 0;
    free(work);
    work = next;
    len = nlen;
    c.applied = true;
    ++applied;
  }
  if (applied) {
    wchar_t *nb = (wchar_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))(sizeof(wchar_t) * (size_t)(len + 1), 0);
    if (nb) {
      memcpy(nb, work, sizeof(wchar_t) * (size_t)(len + 1));
      *(wchar_t **)fstr = nb;
      *(int32_t *)(fstr + 8) = len + 1;
      *(int32_t *)(fstr + 12) = len + 1;
      ((tFMemFreeTune)(g_base + RVA_FMEMORY_FREE_TUNE))(data);
    } else {
      applied = 0;
    }
  }
  free(work);
  if (total)
    Logf("tune: %s -- balancing version %s: %d of %d value(s) applied%s%s", table, g_tuneVersion, applied, total,
         ml ? "; not found:" : "", missing);
}

// The Veteran / Legendary command ship gun rows (2026-11-25; operator: "lets
// add the 2 missing rows"). The cooked DN_Weapons_OTS_DT has a row for
// WP_ONS_AITargetH_weapon01_BP only, so every Veteran / Legendary Onslaught
// host logged "Weapon Data for 'WP_ONS_AITargetH_weapon02_BP' Couldn't be
// found" and "Couldn't find OTS data ... Trying in offline datatable" (462
// lines on 2026-11-24) before HookWeaponGroupLoadRow's retry under weapon01's
// name. Verified in the decompile: UYWeaponGroup::LoadWeaponDataTableRow
// (0x518EE0) asks the tune manager first (0x3CA770 -> map +0x3A0, built by
// 0x3D2130 keyed by each row's "Name") and the host fills that from this very
// JSON (LoadBackupDataTablesFromAssets 0x3C83D0: GetTableAsJSON, parse, +0xD0).
// So copies of weapon01's row under the two names make the lookup succeed at
// the first step. A weapon row holds no projectile: the tier damage stays in
// proj02 / proj03, as measured live with the retry (Veteran 150/300, Legendary
// 200/500 asked). GUESS (as for the retry): the lost rows were copies of
// weapon01's; the three Blueprints agree field for field.
// Runs before the balancing patch, so a published change to these rows lands.
static void AddCommandShipGunRows(uint8_t *fstr) {
  static const char *src = "WP_ONS_AITargetH_weapon01_BP";
  static const char *dst[2] = {"WP_ONS_AITargetH_weapon02_BP", "WP_ONS_AITargetH_weapon03_BP"};
  wchar_t *data = *(wchar_t **)fstr;
  int num = *(int32_t *)(fstr + 8);
  if (!data || num <= 1)
    return;
  int len = num - 1, rs, re;
  if (!TuneFindRow(data, len, src, &rs, &re)) {
    Logf("command ship gun rows: %s not in DN_Weapons_OTS_DT's JSON -- nothing added", src);
    return;
  }
  int rowLen = re - rs + 1;
  int addLen = 0;
  wchar_t *ins = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(2 * (rowLen + 2) + 1));
  if (!ins)
    return;
  char added[96];
  added[0] = 0;
  for (int i = 0; i < 2; ++i) {
    int ds, de;
    if (TuneFindRow(data, len, dst[i], &ds, &de))
      continue; // the table has it (a different build): keep the game's
    ins[addLen++] = L',';
    ins[addLen++] = L'\n';
    wchar_t *row = ins + addLen;
    memcpy(row, data + rs, sizeof(wchar_t) * (size_t)rowLen);
    addLen += rowLen;
    // The row's "Name" value is its first mention of the name; the two names
    // have weapon01's length, so it is renamed in place.
    size_t nl = strlen(src);
    for (int k = 0; k + (int)nl <= rowLen; ++k)
      if (WideIs(row + k, src)) {
        for (size_t c = 0; c < nl; ++c)
          row[k + c] = (wchar_t)(unsigned char)dst[i][c];
        break;
      }
    strcat_s(added, sizeof added, added[0] ? ", " : "");
    strcat_s(added, sizeof added, dst[i] + 17); // "weapon02_BP"
  }
  if (!addLen) {
    free(ins);
    return;
  }
  // Inserted right after weapon01's row: inside the row array, so the JSON
  // stays one array of row objects.
  int nlen = len + addLen;
  wchar_t *nb = (wchar_t *)((tFMemoryMalloc)(g_base + RVA_FMEMORY_MALLOC))(sizeof(wchar_t) * (size_t)(nlen + 1), 0);
  if (!nb) {
    free(ins);
    return;
  }
  memcpy(nb, data, sizeof(wchar_t) * (size_t)(re + 1));
  memcpy(nb + re + 1, ins, sizeof(wchar_t) * (size_t)addLen);
  memcpy(nb + re + 1 + addLen, data + re + 1, sizeof(wchar_t) * (size_t)(len - re - 1));
  nb[nlen] = 0;
  free(ins);
  *(wchar_t **)fstr = nb;
  *(int32_t *)(fstr + 8) = nlen + 1;
  *(int32_t *)(fstr + 12) = nlen + 1;
  ((tFMemFreeTune)(g_base + RVA_FMEMORY_FREE_TUNE))(data);
  Logf("command ship gun rows: added WP_ONS_AITargetH_%s to DN_Weapons_OTS_DT as copies of %s", added, src);
}

static void *__fastcall HookGetTableAsJSON(void *table, void *out, uint8_t flags) {
  void *ret = g_origGetTableAsJSON(table, out, flags);
  __try {
    if (!table || !out || !IsReadable(table, sizeof(UObjectMin)))
      return ret;
    const char *name = NameText(((UObjectMin *)table)->Name);
    // Every game table the tune manager loads is a DN_* data table
    // (LoadBackupDataTablesFromAssets 0x3C83D0): weapons, projectiles,
    // officers, battle-ready rules, game modifiers, and every table in
    // Abilities/ and ShipFeats/. Since 2026-12-13 the dashboard edits all of
    // them, so any table a published change names is patched (it was the
    // first three only).
    if (!name || strncmp(name, "DN_", 3) != 0)
      return ret;
    if (strcmp(name, "DN_Weapons_OTS_DT") == 0)
      AddCommandShipGunRows((uint8_t *)out);
    TuneFetchOnce();
    bool named = false;
    for (int i = 0; i < g_tuneCount && !named; ++i)
      named = strcmp(g_tune[i].table, name) == 0;
    if (named) {
      // Two cooked tables are called DN_Projectile_OTS_DT (Projectiles/ and
      // Abilities/); the log names the package so a "not found" is readable.
      UObjectMin *outer = ((UObjectMin *)table)->Outer;
      const char *pkg = outer && IsReadable(outer, sizeof(UObjectMin)) ? NameText(outer->Name) : nullptr;
      Logf("tune: patching %s (%s)", name, pkg ? pkg : "?");
      TunePatchTable(name, (uint8_t *)out);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("tune: EXCEPTION 0x%08X patching a table's JSON; it keeps the game's values", GetExceptionCode());
  }
  return ret;
}

// ---------------------------------------------------------------------------
// Ceres Awakens: a tech cache's buff ends with its collector (on, PodTDM hosts
// only; dn_host_no_ceres_buff_end.txt / DN_HOST_NO_CERES_BUFF_END=1 turns it
// off). Added 2026-10-29.
//
// Grey Box's Ceres Awakens posts (2017 "Join the Harvest", 2020-06 "Ceres
// Awakens"): "When you pick up a pod, every member of your team will get a
// temporary boost ... A pod's effect will expire after 30 seconds--or when the
// captain who collected it is destroyed." Only the 30 s half ran here: the
// pod (AlliedBuffPod_Parent_Pickup_BP, bytecode read 2026-10-29) records
// PickedUpPawn and PickedUpTeam, then for every pawn of that team calls
// RemoveFeat(FeatToActivate), waits 0.2 s and calls AddFeat(FeatToActivate)
// (BuffPod_Weapons / _Energy / _RapidFire / _Modules / _Health /
// _MovementSpeed / _Armor; DN_Feats_BuffPod_OTS_DT: D(30), Energy D(20)). Nothing
// in the Blueprint, the exe or the feat rows watches the collector -- that was
// server-side.
//
// So the mod hooks the AddFeat exec thunk (0x73EDF0, .pdata entry; Step()s the
// FName through Stack->Object +0x18, then calls the body 0x337850). A Blueprint
// call hands the caller's frame to the thunk, so Stack->Object is the pod.
// Each buff pod feat added is remembered per team with the pod's
// PickedUpPawn. When that pawn is killed (HookTdmKilled), the feat is removed
// from every ship of its team (RemoveFeat body 0x359770, as the pod itself
// calls it -- on ships without the feat too), unless a later cache of the
// same kind refreshed it for that team. Log: "ceres: <feat> for team N,
// collector <pawn>" and "ceres: collector <pawn> destroyed -- <feat> removed
// from N ship(s) of team N".
#define RVA_EXEC_ADD_FEAT 0x73EDF0
#define OFF_FFRAME_OBJECT 0x18
#define CERES_BUFF_MS 30000 // the rows' D(30)
static tExecThunk g_origExecAddFeat = nullptr;
struct CeresBuff {
  uint64_t feat;  // FName
  void *collector;
  DWORD at;
};
static CeresBuff g_ceresBuffs[2][8] = {};
static SRWLOCK g_ceresLock = SRWLOCK_INIT;

static bool HostIsPodTDM() {
  const wchar_t *cmd = GetCommandLineW();
  return cmd && wcsstr(cmd, L"-GameMode=PodTDM ") != nullptr;
}
static bool CeresBuffEndOn() {
  static int s_on = -1;
  if (s_on < 0)
    s_on = SwitchOn("DN_HOST_NO_CERES_BUFF_END", "dn_host_no_ceres_buff_end.txt") ? 0 : 1;
  return s_on == 1;
}

static void __fastcall HookExecAddFeat(void *comp, uint8_t *stack, void *result) {
  void *pod = nullptr;
  __try {
    pod = stack ? *(void **)(stack + OFF_FFRAME_OBJECT) : nullptr;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    pod = nullptr;
  }
  g_origExecAddFeat(comp, stack, result);
  __try {
    if (!pod || !ClassChainContains((UObjectMin *)pod, "AlliedBuffPod_Parent_Pickup_BP"))
      return;
    // A buff the game refuses (its answer is the exec thunk's bool result):
    // name the ship, a few pickups in the audited logs gave no buff (2026-12-22).
    static int s_refused = 0;
    if (result && !*(uint8_t *)result && s_refused < 20) {
      ++s_refused;
      void *owner = comp && IsReadable((uint8_t *)comp + OFF_COMPONENT_OWNER, 8) ? *(void **)((uint8_t *)comp + OFF_COMPONENT_OWNER) : nullptr;
      Logf("ceres: %s REFUSED its buff on %s %p", ClassNameOf(pod), owner ? ClassNameOf(owner) : "null", owner);
    }
    static int offPawn = -2, offTeam = -2, offFeat = -2;
    if (offPawn == -2) {
      offPawn = PropOffset((UObjectMin *)pod, "PickedUpPawn");
      offTeam = PropOffset((UObjectMin *)pod, "PickedUpTeam");
      offFeat = PropOffset((UObjectMin *)pod, "FeatToActivate");
      Logf("ceres: pod fields PickedUpPawn +0x%X PickedUpTeam +0x%X FeatToActivate +0x%X", offPawn, offTeam, offFeat);
    }
    if (offPawn < 0 || offTeam < 0 || offFeat < 0)
      return;
    uint8_t *p = (uint8_t *)pod;
    void *collector = *(void **)(p + offPawn);
    int team = p[offTeam];
    uint64_t feat = *(uint64_t *)(p + offFeat);
    if (!collector || (team != 1 && team != 2) || !feat)
      return;
    DWORD now = GetTickCount();
    AcquireSRWLockExclusive(&g_ceresLock);
    CeresBuff *slot = nullptr, *oldest = &g_ceresBuffs[team - 1][0];
    for (auto &b : g_ceresBuffs[team - 1]) {
      if (b.feat == feat) { slot = &b; break; }
      if (b.at < oldest->at) oldest = &b;
    }
    if (!slot) slot = oldest;
    bool fresh = slot->feat != feat || slot->collector != collector || now - slot->at > 1000;
    slot->feat = feat;
    slot->collector = collector;
    slot->at = now;
    ReleaseSRWLockExclusive(&g_ceresLock);
    if (fresh) // once per pickup, not once per teammate
      Logf("ceres: %s for team %d, collector %p (%s)", NameText(*(FNameMin *)&feat), team, collector,
           ClassNameOf(collector));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Logf("ceres: EXCEPTION reading a buff pod");
  }
}

static void CeresOnShipKilled(void *victimPawn) {
  if (!g_origExecAddFeat || !victimPawn)
    return;
  uint64_t feats[8];
  int team = 0, nf = 0;
  DWORD now = GetTickCount();
  AcquireSRWLockExclusive(&g_ceresLock);
  for (int t = 0; t < 2; ++t)
    for (auto &b : g_ceresBuffs[t])
      if (b.collector == victimPawn) {
        if (b.feat && now - b.at <= CERES_BUFF_MS && nf < 8) {
          feats[nf++] = b.feat;
          team = t + 1;
        }
        b = CeresBuff{};
      }
  ReleaseSRWLockExclusive(&g_ceresLock);
  if (!nf)
    return;
  uint8_t *base = (uint8_t *)g_base;
  void **arr = *(void ***)(base + RVA_SHIP_LIST);
  int n = *(int32_t *)(base + RVA_SHIP_LIST + 8);
  if (n <= 0 || n > 512 || !IsReadable(arr, (size_t)n * 8))
    return;
  static int offFeats = -2;
  for (int f = 0; f < nf; ++f) {
    int removed = 0;
    for (int i = 0; i < n; ++i) {
      uint8_t *ship = (uint8_t *)arr[i];
      if (!ship || ShipTeam(ship) != team)
        continue;
      if (offFeats == -2)
        offFeats = PropOffset((UObjectMin *)ship, "m_featsComponent");
      if (offFeats < 0)
        return;
      void *comp = *(void **)(ship + offFeats);
      if (!comp)
        continue;
      ((tRemoveFeat)(g_base + RVA_FEATS_REMOVE_FEAT))(comp, feats[f]);
      ++removed;
    }
    Logf("ceres: collector %p destroyed -- %s removed from %d ship(s) of team %d", victimPawn,
         NameText(*(FNameMin *)&feats[f]), removed, team);
  }
}

// ---------------------------------------------------------------------------
// Slots of players who left (2026-11-09)
//
// Every per-player table in this file is keyed by a controller or player-state
// POINTER, and was cleared only when the player's match result was taken (the
// Take* functions at the end of the match). A player who left mid-match kept
// his slots, and the engine reuses freed actor memory: a controller or player
// state created later at the same address would have inherited them -- the
// leaver's scoring event counts and kills (XP, ribbons and contract kills paid
// to the wrong player), his seconds per class and fair-play figures, a
// controller marked "named" and team-synced although the new player was
// neither, and in Havoc the leaver's bought boosts. Not observed in a log;
// found by reading. So once a second (PlayersTick) every slot whose owner is
// no longer in the GameState's PlayerArray is cleared, and the clearing is
// logged. The result-time Take* calls are unaffected: a player at his end of
// match is still in the array.
static void PruneDeparted(uint8_t **arr, int count) {
  auto present = [&](void *obj, bool asController) {
    for (int i = 0; i < count; ++i) {
      uint8_t *pri = arr[i];
      if (!IsReadable(pri, OFF_ACTOR_OWNER + 8))
        continue;
      if (asController ? *(void **)(pri + OFF_ACTOR_OWNER) == obj : (void *)pri == obj)
        return true;
    }
    return false;
  };
  for (auto &p : g_seen)
    if (p.pc && !present(p.pc, true)) {
      Logf("left: controller %p is no longer in the match -- its name/team slot cleared", p.pc);
      p = PlayerSeen{};
    }
  for (auto &c : g_controllerPIDs)
    if (c.pc && !present(c.pc, true))
      c = ControllerPID{};
  for (auto &p : g_hvcPlayers)
    if (p.pc && !present(p.pc, true))
      memset(&p, 0, sizeof p);
  AcquireSRWLockExclusive(&g_checksLock);
  for (auto &h : g_humanChecks)
    if (h.pc && !present(h.pc, true))
      h = HumanCheck{};
  ReleaseSRWLockExclusive(&g_checksLock);
  AcquireSRWLockExclusive(&g_eventTotalsLock);
  for (auto &t : g_eventTotals)
    if (t.pri && !present(t.pri, false)) {
      Logf("left: player state %p is no longer in the match -- %d scoring event(s) dropped", t.pri, t.events);
      t = EventTotals{};
    }
  ReleaseSRWLockExclusive(&g_eventTotalsLock);
  AcquireSRWLockExclusive(&g_killLogLock);
  for (auto &k : g_killLogs)
    if (k.pri && !present(k.pri, false))
      k = KillLog{};
  ReleaseSRWLockExclusive(&g_killLogLock);
  AcquireSRWLockExclusive(&g_classTimeLock);
  for (auto &c : g_classTimes)
    if (c.pri && !present(c.pri, false))
      c = ClassTime{};
  ReleaseSRWLockExclusive(&g_classTimeLock);
}

static DWORD WINAPI Startup(LPVOID) {
  if (!IsBattleServer())
    return 0; // a client. Do nothing at all, and say nothing.

  LogOpen();

  g_base = (uintptr_t)GetModuleHandleW(L"DreadGame-Win64-Shipping.exe");
  if (!g_base) {
    Logf("could not find DreadGame-Win64-Shipping.exe in this process. "
         "Standing down.");
    return 0;
  }
  Logf("battle server detected and enabled. module base 0x%llX",
       (unsigned long long)g_base);

  if (MH_Initialize() != MH_OK) {
    Logf("MH_Initialize failed. Standing down.");
    return 0;
  }

  void *target = (void *)(g_base + RVA_FIND_LOADOUT_BY_ID);
  if (MH_CreateHook((LPVOID)target, (LPVOID)&HookFindLoadoutByID,
                    (LPVOID *)&g_origFindLoadoutByID) != MH_OK ||
      MH_EnableHook(target) != MH_OK) {
    Logf("failed to hook FindLoadoutByID at RVA 0x%X. Standing down.",
         RVA_FIND_LOADOUT_BY_ID);
    return 0;
  }

  Logf("installed: FindLoadoutByID hooked at RVA 0x%X (%p). Waiting for a "
       "loadout lookup.",
       RVA_FIND_LOADOUT_BY_ID, target);

  // Dedicated net mode. Installed here, before the map loads, so every
  // GetNetMode the orbit code asks is answered the same way.
  {
    void *nm = (void *)(g_base + RVA_NETDRIVER_GET_NET_MODE);
    if (MH_CreateHook((LPVOID)nm, (LPVOID)&HookGetNetMode, (LPVOID *)&g_origGetNetMode) != MH_OK ||
        MH_EnableHook(nm) != MH_OK) {
      Logf("net mode: FAILED to hook UNetDriver::GetNetMode at RVA 0x%X (%p). "
           "The host stays a listen server and players will stay in orbit.",
           RVA_NETDRIVER_GET_NET_MODE, nm);
    } else {
      Logf("installed: UNetDriver::GetNetMode hooked at RVA 0x%X (%p). A server "
           "net driver now reports DEDICATED.",
           RVA_NETDRIVER_GET_NET_MODE, nm);
    }
  }

  {
    void *ps = (void *)(g_base + RVA_PLATFORM_SLEEP);
    if (MH_CreateHook((LPVOID)ps, (LPVOID)&HookPlatformSleep, (LPVOID *)&g_origPlatformSleep) != MH_OK ||
        MH_EnableHook(ps) != MH_OK)
      Logf("frame limiter: FAILED to hook FPlatformProcess::Sleep at RVA 0x%X; the busy wait stays", RVA_PLATFORM_SLEEP);
    else
      Logf("installed: FPlatformProcess::Sleep hooked at RVA 0x%X (frame limiter)", RVA_PLATFORM_SLEEP);
  }

  // Not switchable: without it a host dies whenever restrictions change.
  InstallSwitchedHook("restrictions (ClientSetPlayerRestrictions_Implementation)",
                      RVA_CLIENT_SET_PLAYER_RESTRICTIONS_IMPL,
                      (void *)&HookClientSetPlayerRestrictions,
                      (void **)&g_origClientSetPlayerRestrictions);
  InstallSwitchedHook("restrictions (ClientSetPlayerRestrictions RPC, local controller)",
                      RVA_CLIENT_SET_PLAYER_RESTRICTIONS_RPC,
                      (void *)&HookClientSetPlayerRestrictionsRPC,
                      (void **)&g_origClientSetPlayerRestrictionsRPC);

  InstallSwitchedHook("respawn filter (ClientApplyRespawnFilter RPC, re-entrancy guard)",
                      RVA_CLIENT_APPLY_RESPAWN_FILTER_RPC,
                      (void *)&HookClientApplyRespawnFilter,
                      (void **)&g_origClientApplyRespawnFilter);

  InstallSwitchedHook("scoring table (UYScoringEventManager::InitializeData)",
                      RVA_SCORING_INIT_DATA, (void *)&HookScoringInitData,
                      (void **)&g_origScoringInitData);
  InstallSwitchedHook("scoring mode log (scoring table copy)", RVA_SCORING_COPY,
                      (void *)&HookScoringCopy, (void **)&g_origScoringCopy);

  InstallSwitchedHook("conquest scoring manager (game mode creator A)", RVA_GM_CREATE_SCORING_MGR_A,
                      (void *)&HookCreateScoringMgrA, (void **)&g_origCreateScoringMgrA);
  InstallSwitchedHook("conquest scoring manager (game mode creator B)", RVA_GM_CREATE_SCORING_MGR_B,
                      (void *)&HookCreateScoringMgrB, (void **)&g_origCreateScoringMgrB);
  InstallSwitchedHook("conquest capture (YCapturePoint::OnCaptured: point owner + capture score)",
                      RVA_CP_ON_CAPTURED, (void *)&HookCpOnCaptured, (void **)&g_origCpOnCaptured);
  InstallSwitchedHook("conquest POINT DEFENDED (the team's points for CheckProtectCP)", RVA_EMPTY_LIST_STUB,
                      (void *)&HookEmptyListStub, (void **)&g_origEmptyListStub);
  InstallSwitchedHook("conquest / te spawns (YGameMode player-start chooser)", RVA_GM_CHOOSE_PLAYER_START,
                      (void *)&HookChoosePlayerStart, (void **)&g_origChoosePlayerStart);
  InstallSwitchedHook("team option (YGameMode_Multiplayer SetTeamFromName: \"1\"/\"2\"/\"3\" -> \"TEAMn\")",
                      RVA_GM_SET_TEAM_FROM_NAME, (void *)&HookSetTeamFromName,
                      (void **)&g_origSetTeamFromName);
  if (!TeSpawnsEnabled())
    Logf("te spawns: OFF (dn_host_no_te_spawns.txt / DN_HOST_NO_TE_SPAWNS=1)");

  InstallSwitchedHook("eom stats (ClientStartEndOfMatchTransition)",
                      RVA_CLIENT_START_EOM_TRANSITION,
                      (void *)&HookClientStartEomTransition,
                      (void **)&g_origClientStartEomTransition);

  // The game-mode timer carries the bots AND the per-second
  // team/name/bot-balance pass (PlayersTick).
  InstallSwitchedHook("bot class choice (GetRandSpawnForNPC: counter an unbalanced enemy team)",
                      RVA_GET_RAND_SPAWN_FOR_NPC, (void *)&HookGetRandSpawnForNpc,
                      (void **)&g_origGetRandSpawnForNpc);
  InstallSwitchedHook("bot paths: pick helper clients (0x28B230: never the host's own controller first)",
                      RVA_DN_PICK_CLIENTS, (void *)&HookDnPickClients, (void **)&g_origDnPickClients);
  InstallSwitchedHook("bot paths: requests (0x28ACF0, counted)", RVA_DN_AVAILABLE_CLIENTS,
                      (void *)&HookDnAvailableClients, (void **)&g_origDnAvailableClients);
  InstallSwitchedHook("bot paths: results (0x28C430, answered / timed out counted)", RVA_DN_TAKE_PATH_RESULT,
                      (void *)&HookDnTakePathResult, (void **)&g_origDnTakePathResult);
  InstallSwitchedHook("quick comms to bots (0x262B70: SendTeamShortCommand, logged; more bots answer team commands)",
                      RVA_SEND_TEAM_SHORT_COMMAND, (void *)&HookSendTeamShortCommand,
                      (void **)&g_origSendTeamShortCommand);
  InstallSwitchedHook("ability rules at possess (0x295840: fire rules for the fitted modules)", RVA_NPC_POSSESS_RULES,
                      (void *)&HookNpcPossessRules, (void **)&g_origNpcPossessRules);
  // One hook for both (see HookNpcApplyControlValues).
  InstallSwitchedHook("bot controller values (0x29C5F0: own ship type only; onslaught ability slots; bot tuning; "
                      "borrowed fire rules for players' modules)",
                      RVA_ASSIGN_CONTROLLER_RULES,
                      SwitchOn("DN_HOST_NO_ONS_ABILITY_SLOTS", "dn_host_no_ons_ability_slots.txt")
                          ? (void *)&HookAssignControllerRules
                          : (void *)&HookNpcApplyControlValues,
                      (void **)&g_origAssignControllerRules);
  InstallSwitchedHook("bot fit (0x254B40: a random player's loadout and skin on each bot)",
                      RVA_BOT_FIT_FROM_DATASET, (void *)&HookBotFitFromDataset,
                      (void **)&g_origBotFitFromDataset);
  InstallSwitchedHook("game-mode timer (bc ai, teams, names, bot balance)",
                      RVA_GAMEMODE_MP_TIMER, (void *)&HookGameModeTimer,
                      (void **)&g_origGameModeTimer);
  InstallSwitchedHook("bot team fill (targets without the humans' places)", RVA_FILL_BOT_TEAMS,
                      (void *)&HookFillBotTeams, (void **)&g_origFillBotTeams);
  // Off with dn_host_no_net_stats.txt / DN_HOST_NO_NET_STATS=1: the one hook
  // on the engine's per-frame network path. Drop the switch once a live
  // match has logged sensible "net:" lines.
  if (!SwitchOn("DN_HOST_NO_NET_STATS", "dn_host_no_net_stats.txt"))
    InstallSwitchedHook("net stats per player (UNetConnection::Tick)", RVA_NETCONN_TICK,
                        (void *)&HookNetConnTick, (void **)&g_origNetConnTick);
  else
    Logf("net stats: OFF (dn_host_no_net_stats.txt / DN_HOST_NO_NET_STATS=1)");

  InstallSwitchedHook("healer record (YPawn heal, for Cut The Lifeline)", RVA_PAWN_HEAL, (void *)&HookPawnHeal,
                      (void **)&g_origPawnHeal);
  InstallSwitchedHook("original match xp (AssignScoringReward)", RVA_ASSIGN_SCORING_REWARD,
                      (void *)&HookAssignScoringReward, (void **)&g_origAssignScoringReward);

  if (HostIsTE()) {
    InstallSwitchedHook("te fighters while eliminated (AYPlayerController::SpawnPlayer)", RVA_SPAWN_PLAYER,
                        (void *)&HookTeSpawnPlayer, (void **)&g_origTeSpawnPlayer);
    InstallSwitchedHook("te ready-up (ServerPlayerReadyUpForMatch exec)", RVA_EXEC_SERVER_READY_FOR_MATCH,
                        (void *)&HookExecReadyForMatch, (void **)&g_origExecReadyForMatch);
    Logf("te: winners keep their ship %s; team HUD %s", TeWinnerLockOn() ? "ON" : "OFF (dn_host_no_te_winner_lock.txt)",
         TeHudOn() ? "ON" : "OFF (dn_host_no_te_hud.txt)");
  }
  if (HostIsEscalation()) {
    InstallSwitchedHook("escalation fighters (AYPlayerController::SpawnPlayer)", RVA_SPAWN_PLAYER,
                        (void *)&HookEscSpawnPlayer, (void **)&g_origEscSpawnPlayer);
    InstallSwitchedHook("escalation spawns (AYGameMode::SpawnDefaultPawn)", RVA_GM_SPAWN_DEFAULT_PAWN,
                        (void *)&HookEscSpawnDefaultPawn, (void **)&g_origEscSpawnDefaultPawn);
    InstallSwitchedHook("escalation ship levels (UYLoadoutManager loadout validity)", RVA_LOADOUT_IS_REGISTERED,
                        (void *)&HookEscGate, (void **)&g_origLoadoutGate);
    Logf("escalation: ON -- fighters, then light %d / medium %d / heavy %d / dreadnought %d points, a lost ship "
         "drops %d levels", kEscLevelScore[1], kEscLevelScore[2], kEscLevelScore[3], kEscLevelScore[4], ESC_DEATH_DROP);
  }
  bool ceres = HostIsPodTDM() && CeresBuffEndOn();
  if (ceres)
    InstallSwitchedHook("ceres buffs end with their collector (AddFeat exec)", RVA_EXEC_ADD_FEAT,
                        (void *)&HookExecAddFeat, (void **)&g_origExecAddFeat);
  else if (HostIsPodTDM())
    Logf("ceres: buffs outlive their collector (dn_host_no_ceres_buff_end.txt / DN_HOST_NO_CERES_BUFF_END=1)");
  InstallSwitchedHook("conquest kill record + havoc kill score (Multiplayer Killed)", RVA_MULTIPLAYER_KILLED,
                      (void *)&HookMultiplayerKilled, (void **)&g_origMultiplayerKilled);
  // These modes ride on the same two hooks; each acts only on its own mode.
  InstallSwitchedHook("onslaught points + te ships lost (TDM Killed)", RVA_TDM_KILLED,
                      (void *)&HookTdmKilled, (void **)&g_origTdmKilled);
  InstallSwitchedHook("winner by points / rounds (TDM leader)", RVA_TDM_DETERMINE_LEADER,
                      (void *)&HookDetermineLeader, (void **)&g_origDetermineLeader);

  InstallSwitchedHook("command ship gun rows (LoadWeaponDataTableRow)", RVA_WEAPON_GROUP_LOAD_ROW,
                      (void *)&HookWeaponGroupLoadRow, (void **)&g_origWeaponGroupLoadRow);
  InstallSwitchedHook("balancing (GetTableAsJSON, /battle/tune)", RVA_GET_TABLE_AS_JSON,
                      (void *)&HookGetTableAsJSON, (void **)&g_origGetTableAsJSON);
  InstallSwitchedHook("ship clicks (AYPlayerController ship pick)", RVA_PLAYER_CLICKED_SHIP,
                      (void *)&HookPlayerClickedShip, (void **)&g_origPlayerClickedShip);
  InstallSwitchedHook("missile split (short-lived launcher's target search)", RVA_TURRET_FIND_TARGET,
                      (void *)&HookTurretFindTarget, (void **)&g_origTurretFindTarget);
  InstallSwitchedHook("flagship when no ship is picked (spawn loadout lookup)", RVA_SPAWN_LOADOUT_LOOKUP,
                      (void *)&HookSpawnLoadoutLookup, (void **)&g_origSpawnLoadoutLookup);
  // Always hooked since 2026-11-05: the fair-play damage check rides on it;
  // the switch now only silences the command ship gun log.
  g_onsGunLog = !SwitchOn("DN_HOST_NO_ONS_GUN_LOG", "dn_host_no_ons_gun_log.txt");
  InstallSwitchedHook(g_onsGunLog ? "fair-play damage check + command ship gun log (YPawn::TakeDamage)"
                                  : "fair-play damage check (YPawn::TakeDamage; gun log off)",
                      RVA_PAWN_TAKE_DAMAGE, (void *)&HookPawnTakeDamage, (void **)&g_origPawnTakeDamage);

  if (HostIsTurboTDM()) {
    g_featsTurbo = true;
    InstallSwitchedHook("turbo bot tier (AYGameMode_Multiplayer::GetAISpawnTier)", RVA_GET_AI_SPAWN_TIER,
                        (void *)&HookGetAiSpawnTier, (void **)&g_origGetAiSpawnTier);
  }

  if (HostIsHavoc()) {
    g_featsHavoc = true;
    InstallSwitchedHook("havoc director (compiled-out native exec thunk)", RVA_EMPTY_EXEC_THUNK,
                        (void *)&HookEmptyExecThunk, (void **)&g_origEmptyExecThunk);
    InstallSwitchedHook("havoc enemy list + wave xp (compiled-out int-parm exec thunk)", RVA_INT_PARM_EXEC_THUNK,
                        (void *)&HookIntParmExecThunk, (void **)&g_origIntParmExecThunk);
    InstallSwitchedHook("havoc kill xp (compiled-out int+object exec thunk)", RVA_INT_OBJ_PARM_EXEC_THUNK,
                        (void *)&HookIntObjParmExecThunk, (void **)&g_origIntObjParmExecThunk);
    InstallSwitchedHook("havoc wave over (compiled-out bool-parm exec thunk)", RVA_BOOL_PARM_EXEC_THUNK,
                        (void *)&HookBoolParmExecThunk, (void **)&g_origBoolParmExecThunk);
    InstallSwitchedHook("havoc ready up (ServerReadyUpPlayerForNextWave exec thunk)", RVA_HVC_READY_UP_THUNK,
                        (void *)&HookHavocReadyUpThunk, (void **)&g_origHavocReadyUpThunk);
    InstallSwitchedHook("havoc unready (ServerUnReadyPlayerForNextWave exec thunk)", RVA_HVC_UNREADY_THUNK,
                        (void *)&HookHavocUnReadyThunk, (void **)&g_origHavocUnReadyThunk);
    InstallSwitchedHook("havoc upgrade pick (ServerReceiveSelectedUpgradeIndex_Implementation)",
                        RVA_HVC_SERVER_SELECTED_UPGRADE_IMPL, (void *)&HookHvcSelectedUpgrade,
                        (void **)&g_origHvcSelectedUpgrade);
    if (HavocRespawnBlockOn())
      InstallSwitchedHook("havoc respawn block (game mode spawn gate, SpawnPlayer)", RVA_GM_SPAWN_GATE,
                          (void *)&HookSpawnGate, (void **)&g_origSpawnGate);
    else
      Logf("havoc respawn block: OFF (dn_host_no_havoc_respawn_block.txt / DN_HOST_NO_HAVOC_RESPAWN_BLOCK=1)");
    InstallSwitchedHook("havoc respawn ship gate (UYLoadoutManager loadout validity)", RVA_LOADOUT_IS_REGISTERED,
                        (void *)&HookLoadoutGate, (void **)&g_origLoadoutGate);
    InstallSwitchedHook("havoc respawn ship (UYLoadoutManager::ActivateLoadout)", RVA_ACTIVATE_LOADOUT,
                        (void *)&HookActivateLoadout, (void **)&g_origActivateLoadout);
  }

  if (g_featsTurbo || g_featsHavoc)
    InstallSwitchedHook(g_featsTurbo ? "turbo modifiers (UYFeatsComponent setup)"
                                     : "havoc boosts (UYFeatsComponent setup)",
                        RVA_FEATS_COMPONENT_BEGIN, (void *)&HookFeatsBegin, (void **)&g_origFeatsBegin);

  InstallSwitchedHook("ship physics (UYVehicleMovementComp view cull)",
                      RVA_VEHICLE_VIEW_CULL_SETUP, (void *)&HookVehicleViewCull,
                      (void **)&g_origVehicleViewCull);

  return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hModule);
    CreateThread(NULL, 0, Startup, NULL, 0, NULL);
  }
  return TRUE;
}

// ---------------------------------------------------------------------------
// wer.dll stand-in exports
//
// The game imports these four from wer.dll (Windows Error Reporting) and
// resolves them from its own directory first, which is how this DLL gets loaded
// without an injector. They are no-ops: the engine only calls them while
// writing a crash report, and a host that is writing a crash report has already
// lost the match. See README.md -- this is the deployment mechanism, not part
// of the fix.
// ---------------------------------------------------------------------------

extern "C" __declspec(dllexport) void WerReportAddFile() {}
extern "C" __declspec(dllexport) void WerReportSubmit() {}
extern "C" __declspec(dllexport) void WerReportSetParameter() {}
extern "C" __declspec(dllexport) void WerReportCreate() {}
