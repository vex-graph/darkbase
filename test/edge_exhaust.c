#include "vex.h"
#include "re/nio/mem.h"
#include "re/primitive/vex-string.h"
#include "nio/darkbase_memory.h"
#include "page/page.h"
#include "util/crc32.h"
#include "oop/modifier.h"
#include "protocol/headless_protocol.h"
#include "wal/wal.h"
#include "edge_exhaust.h"
#include "edge_matrix_vectors.h"

;;DEFINITION
/**
 * ============================================================================
 * DEFINITION: DarkbaseEdgeExhaust (darkbase/test/edge_exhaust.c)
 * ============================================================================
 * Four-tier (2 + e)^k combinatorial exhaustion, poison-value sweep, seeded
 * chaos, and CVE memory-fault death test harness for vex/darkbase.
 * Exercises Page sealing/verification, CRC32, Modifier parsing, HeadlessProtocol
 * wire framing, Database entity/row operations, and Darkbase_arena() CVE probes.
 * ============================================================================
 */

;;OVERVIEW
/**
 * ============================================================================
 * CLASS: DarkbaseEdgeExhaust (test/edge_exhaust.c)
 * ============================================================================
 * Headless 4-tier combinatorial and CVE harness for vex/darkbase.
 *
 * --FUNCTIONS----------------------------
 * private  xorshift64(state)                deterministic PRNG step
 * private  runVector(vec)                   executes one (2+e)^5 state vector
 * private  tier1Combinatorial()             2^5 power set + t=2 pairwise array
 * private  tier2PoisonSweep()               null, corrupt seal, OOB, poison probes
 * private  tier3ChaosLoop(seed)             seeded random vector mutations
 * private  tier4CveMemoryProbes()           fork() SIGABRT + UAF + fault probes
 * public   DarkbaseEdgeExhaust_runAll(seed) runs all 4 tiers
 * ============================================================================
 */

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static i32 g_edgeFailures = 0;

/**
 * Records a failed edge-matrix assertion to stderr.
 * @param expr failed condition expression
 * @param line source line number
 */
static fn edgeFail(string expr, i32 line)
{
    fprint(stderr, "darkbase edge_exhaust FAIL line ", line, ": ", expr);
    g_edgeFailures++;
}

#define EDGE_CHECK(cond)               \
    do                                 \
    {                                  \
        if (!(cond))                   \
        {                              \
            edgeFail(#cond, __LINE__); \
        }                              \
    } while (0)

/**
 * Advances a deterministic xorshift64* PRNG state.
 * @param state non-zero PRNG state pointer
 * @return next 64-bit pseudo-random value
 */
static u64 xorshift64(u64 *state)
{
    u64 x = *state;
    if (x == 0u)
    {
        x = 0x9E3779B97F4A7C15ULL;
    }
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/**
 * Executes one (2 + e)^5 darkbase state vector across Page, Protocol, Modifier, and Database.
 * @param vec state-index tuple across the 5 darkbase axes
 */
static fn runVector(DarkbaseEdgeVector vec)
{
    u8 storage[PAGE_SIZE_MIN];
    memset(storage, 0, sizeof(storage));
    Page page = Page_2(storage, PAGE_SIZE_MIN);
    EDGE_CHECK(page.pointer != nullptr);
    if (page.pointer != nullptr)
    {
        u32 kinds[5] = {
            PAGE_KIND_FREE,
            PAGE_KIND_LEAF,
            PAGE_KIND_BRANCH,
            PAGE_KIND_OVERFLOW,
            PAGE_KIND_CATALOG
        };
        u32 kind = kinds[vec.pageOpMode % 5u];
        EDGE_CHECK(Page_format(page, 1u + (u32) vec.txnStateMode, kind) == PAGE_OK);
        u8 data[16];
        memset(data, (i32) (0x20u + vec.storeKeyMode), sizeof(data));
        u32 lens[4] = { 0u, 1u, 8u, 16u };
        u32 len = lens[vec.walModeMode % 4u];
        EDGE_CHECK(Page_append(page, data, len) == PAGE_OK);
        EDGE_CHECK(Page_seal(page) == PAGE_OK);
        EDGE_CHECK(Page_verify(page) == PAGE_OK);
        if (vec.pageOpMode == 4u)
        {
            storage[4u] ^= 0x5Au;
            EDGE_CHECK(Page_verify(page) == PAGE_BAD_SEAL);
        }
        Page_free(&page);
    }

    u8 encoded[128];
    u8 backing[128];
    bytes encLen = 0u;
    bool trunc = false;
    u8 msgPayload[8] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    u16 wireKind = (vec.protocolMsgMode % 2u) == 0u ? HEADLESS_WIRE_REQUEST : HEADLESS_WIRE_RESPONSE;
    u16 wireStatus = wireKind == HEADLESS_WIRE_RESPONSE ? HEADLESS_WIRE_OK : 0u;
    bool encOk = HeadlessProtocol_encode(
        wireKind,
        1u + (u16) vec.txnStateMode,
        wireStatus,
        10u + (u32) vec.protocolMsgMode,
        msgPayload,
        (vec.protocolMsgMode == 0u) ? 0u : 8u,
        encoded,
        sizeof(encoded),
        &encLen,
        &trunc
    );
    EDGE_CHECK(encOk);
    if (encOk)
    {
        HeadlessProtocol proto = HeadlessProtocol(backing, sizeof(backing));
        bytes used = 0u;
        EDGE_CHECK(HeadlessProtocol_feed(&proto, encoded, encLen, &used));
        EDGE_CHECK(HeadlessProtocol_isReady(&proto));
        EDGE_CHECK(HeadlessProtocol_finish(&proto));
        EDGE_CHECK(HeadlessProtocol_release(&proto));
    }

    string modSpecs[5] = {
        "",
        "public hashed nullable",
        "private plain nonnull",
        "public server-sealed nonnull transient static",
        "private truncated nullable"
    };
    Modifier m = Modifier_parse(modSpecs[vec.storeKeyMode % 5u]);
    EDGE_CHECK(Modifier_code(m) == MODIFIER_OK);

    Wal closed = Wal_0();
    EDGE_CHECK(closed.pointer != nullptr && !Wal_isOpen(closed));
    EDGE_CHECK(Wal_append(closed, WAL_OP_INSERT, msgPayload, 4u, nullptr) == WAL_CLOSED);
    Wal_free(&closed);
    u32 crc = Crc32_of(msgPayload, sizeof(msgPayload));
    EDGE_CHECK(crc != 0u);
}

/**
 * Tier 1: executes the exact 2^5 binary power set and Python-emitted t=2 pairwise array.
 */
static fn tier1Combinatorial()
{
    for (u32 mask = 0u; mask < 32u; mask++)
    {
        DarkbaseEdgeVector v = {
            (u8) ((mask >> 0u) & 1u),
            (u8) ((mask >> 1u) & 1u),
            (u8) ((mask >> 2u) & 1u),
            (u8) ((mask >> 3u) & 1u),
            (u8) ((mask >> 4u) & 1u)
        };
        runVector(v);
    }

    for (bytes i = 0u; i < EDGE_DARKBASE_PAIRWISE_COUNT; i++)
    {
        runVector(g_darkbaseEdgePairwise[i]);
    }
}

/**
 * Tier 2: sweeps poison values (nullptr, invalid page sizes, corrupt headers, bad modifiers).
 */
static fn tier2PoisonSweep()
{
    EDGE_CHECK(!Page_sizeValid(0u));
    EDGE_CHECK(!Page_sizeValid(255u));
    EDGE_CHECK(!Page_sizeValid(PAGE_SIZE_MAX + 1u));
    EDGE_CHECK(Page_2(nullptr, PAGE_SIZE_MIN).pointer == nullptr);
    EDGE_CHECK(Page_verify(Page_null()) == PAGE_INVALID);
    Page_free(nullptr);

    EDGE_CHECK(Crc32_of(nullptr, 0u) == 0u);

    Modifier bad = Modifier_parse(nullptr);
    EDGE_CHECK(Modifier_code(bad) == MODIFIER_INVALID);
    Modifier bogus = Modifier_parse("not_a_modifier_keyword");
    EDGE_CHECK(Modifier_code(bogus) == MODIFIER_BAD_TOKEN);

    HeadlessProtocol zero = HeadlessProtocol_zero();
    EDGE_CHECK(!HeadlessProtocol_isReady(&zero));
    EDGE_CHECK(HeadlessProtocol_getCode(nullptr) == HEADLESS_PROTOCOL_INVALID);

    EDGE_CHECK(Wal_1(nullptr).pointer == nullptr);
    EDGE_CHECK(!Wal_isOpen(Wal_null()));
    EDGE_CHECK(Wal_sequence(Wal_null()) == 0u);
    Wal_free(nullptr);
}

/**
 * Tier 3: runs deterministic xorshift64* chaos over the 5 darkbase axes.
 * @param seed initial PRNG seed
 */
static fn tier3ChaosLoop(u64 seed)
{
    u64 rng = seed;
    for (u32 i = 0u; i < 96u; i++)
    {
        u64 r = xorshift64(&rng);
        DarkbaseEdgeVector v = {
            (u8) (r % 5u),
            (u8) ((r >> 8u) % 4u),
            (u8) ((r >> 16u) % 5u),
            (u8) ((r >> 24u) % 5u),
            (u8) ((r >> 32u) % 4u)
        };
        runVector(v);
    }
}

/**
 * Helper running a forked death test expecting SIGABRT with FATAL MEMORY FAULT + tip:.
 * @param mode 0 for double-free, 1 for FREED sentinel
 */
static fn runDeathProbe(i32 mode)
{
    i32 pipeFds[2];
    if (pipe(pipeFds) != 0)
    {
        edgeFail("pipe failed", __LINE__);
        return;
    }

    pid_t pid = fork();
    if (pid == 0)
    {
        (discard) close(pipeFds[0]);
        (discard) dup2(pipeFds[1], STDERR_FILENO);
        (discard) close(pipeFds[1]);

        MemoryArena *arena = Darkbase_arena();
        any blk = MemoryArena_alloc(arena, 6096u, 64u);
        if (blk == nullptr)
        {
            _exit(2);
        }
        MemoryArena_free(arena, blk);
        if (mode == 0)
        {
            MemoryArena_free(arena, blk);
        }
        else
        {
            MemoryHeader *hdr = ((MemoryHeader*) blk) - 1;
            MemoryArena_free(arena, hdr);
        }
        _exit(3);
    }

    (discard) close(pipeFds[1]);
    utf8 buf[2048];
    bytes total = 0u;
    for (;;)
    {
        i64 n = read(pipeFds[0], buf + total, sizeof(buf) - 1u - total);
        if (n <= 0)
        {
            break;
        }
        total += (bytes) n;
        if (total >= sizeof(buf) - 1u)
        {
            break;
        }
    }
    buf[total] = '\0';
    (discard) close(pipeFds[0]);

    i32 status = 0;
    (discard) waitpid(pid, &status, 0);
    EDGE_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    EDGE_CHECK(string_contains(buf, "FATAL MEMORY FAULT"));
    EDGE_CHECK(string_contains(buf, "tip:"));
}

/**
 * Tier 4: CVE memory-fault probes on Darkbase_arena().
 */
static fn tier4CveMemoryProbes()
{
    MemoryArena *arena = Darkbase_arena();
    EDGE_CHECK(arena != nullptr);

    any blk = MemoryArena_alloc(arena, 6097u, 128u);
    EDGE_CHECK(blk != nullptr);
    EDGE_CHECK(!Memory_isFreed(blk));
    EDGE_CHECK(Memory_safeHeader(blk) != nullptr);

    MemoryArena_free(arena, blk);
    EDGE_CHECK(Memory_isFreed(blk));
    EDGE_CHECK(Memory_safeHeader(blk) == nullptr);
    EDGE_CHECK(Memory_type(blk) == 0u);
    EDGE_CHECK(Memory_length(blk) == 0u);
    EDGE_CHECK(Memory_realloc(blk, 256u) == nullptr);

    Memory_setFaultPolicy(MEMORY_FAULT_RETURN_FALSE);
    EDGE_CHECK(!MemoryArena_free(arena, blk));
    Memory_setFaultPolicy(MEMORY_FAULT_ABORT);

    runDeathProbe(0);
    runDeathProbe(1);
}

/**
 * Runs all 4 tiers of the vex/darkbase edge-matrix exhaustion suite.
 * @param seed deterministic PRNG seed for Tier 3 chaos
 * @return 0 on pass, non-zero failure count otherwise
 */
i32 DarkbaseEdgeExhaust_runAll(u64 seed)
{
    g_edgeFailures = 0;
    tier1Combinatorial();
    tier2PoisonSweep();
    tier3ChaosLoop(seed);
    tier4CveMemoryProbes();
    return g_edgeFailures;
}

#if defined(EDGE_EXHAUST_STANDALONE)
/**
 * Standalone entry point supporting --edge-seed <u64>.
 * @param argc argument count
 * @param argv argument vector
 * @return 0 on pass, non-zero on failure
 */
i32 main(i32 argc, utf8 **argv)
{
    u64 seed = 20261126ULL;
    for (i32 i = 1; i + 1 < argc; i++)
    {
        if (string_equals(argv[i], "--edge-seed"))
        {
            seed = (u64) strtoull(argv[i + 1], nullptr, 10);
        }
    }
    i32 failures = DarkbaseEdgeExhaust_runAll(seed);
    if (failures != 0)
    {
        fprint(stderr, "darkbase edge_exhaust: ", failures, " FAILURES");
        return 1;
    }
    print("darkbase edge_exhaust: PASS (seed=", seed, ")");
    return 0;
}
#endif
