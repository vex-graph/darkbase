/** database/database_result.c, the DatabaseResult row cursor. */

#include "vex.h"
#include "database/database_result.h"

#include <stdio.h>

#include "oop/darkbase_type.h"
#include "nio/mem.h"
#include "oop/darkbase_type.h"
#include "nio/darkbase_memory.h"

;;DEFINITION
/**
 * ============================================================================
 * DEFINITION: DatabaseResult
 * ============================================================================
 * DatabaseResult is the dest-last cursor over one entity's live rows. It
 * borrows an entity's row-pointer ChunkedList or owns a query's temporary
 * pointer-list container, and holds a
 * count snapshot plus an integer cursor, so stepping never allocates and never
 * copies a row: next() reads the stable row slot and writes the bound pointer
 * into the caller's destination. Rows are the caller's own live struct
 * instances; this class never owns or frees row values. Cold path only (a query
 * cursor is a cold rendezvous, the Cold-Only Reflection Law). Lifetime: free a
 * result before its Database and never race mutation of either list.
 * ============================================================================
 */

;;OVERVIEW
/**
 * ============================================================================
 * CLASS: DatabaseResult (database/database_result.c)
 * ============================================================================
 * the DatabaseResult row cursor.
 *
 * STRUCT FIELDS (Mirroring database/database_result.h):
 * ----------------------------------------------------------------------------
 *   DatabaseResult {
 *     ChunkedList rows; // row-pointer list; ownership of container is explicit
 *     u32 count;    // published rows snapshot
 *     u32 cursor;   // next row index
 *     u32 ownsRows; // owns list container only, never row values
 *   }
 *
 * PRIVATE HELPERS (kept file-local, pure logic, no behavior of their own): none.
 *
 * FUNCTION REGISTRY:
 * ----------------------------------------------------------------------------
 * Public Constructors: (.h) DatabaseResult_0(), _1(source), _2(source, ownsSource)
 * Public Core Functions: (.h) _kind, _check, _next, _count, _position, _rewind
 * Public String Projections: (.h) _toString / _toStringStruct
 * ============================================================================
 */

/** CONSTRUCTORS */

;;GETTER
static inline ChunkedList DatabaseResult_rows(DatabaseResult self)
{
    DatabaseResultData *d = self.pointer;
    return (*d).rows;
}
;;SETTER
static inline fn DatabaseResult_setRows(DatabaseResult self, ChunkedList rows)
{
    DatabaseResultData *d = self.pointer;
    (*d).rows = rows;
}
;;SETTER
static inline fn DatabaseResult_setCount(DatabaseResult self, u32 count)
{
    DatabaseResultData *d = self.pointer;
    (*d).count = count;
}
;;GETTER
static inline u32 DatabaseResult_cursor(DatabaseResult self)
{
    DatabaseResultData *d = self.pointer;
    return (*d).cursor;
}
;;SETTER
static inline fn DatabaseResult_setCursor(DatabaseResult self, u32 cursor)
{
    DatabaseResultData *d = self.pointer;
    (*d).cursor = cursor;
}
;;GETTER
static inline u32 DatabaseResult_ownsRows(DatabaseResult self)
{
    DatabaseResultData *d = self.pointer;
    return (*d).ownsRows;
}
;;SETTER
static inline fn DatabaseResult_setOwnsRows(DatabaseResult self, u32 ownsRows)
{
    DatabaseResultData *d = self.pointer;
    (*d).ownsRows = ownsRows;
}

/**
 * Allocates an empty cursor with no row source; returns nullptr if allocation
 * fails.
 */
DatabaseResult DatabaseResult_0() {
    DatabaseResultData *d = (DatabaseResultData*) MemoryArena_alloc(Darkbase_arena(), TYPE_DB_DATABASE_RESULT_SINGLETON, sizeof(DatabaseResultData));
    if (d == nullptr)
        return DatabaseResult_null();
    DatabaseResult self = DatabaseResult_null();
    self.id = TYPE_DB_DATABASE_RESULT_SINGLETON;
    self.pointer = d;
    DatabaseResult_setRows(self, ChunkedList_zero());
    DatabaseResult_setCount(self, 0u);
    DatabaseResult_setCursor(self, 0u);
    DatabaseResult_setOwnsRows(self, 0u);
    return self;
}

/**
 * Allocates a cursor borrowing the source row list and snapshots its current
 * length; a null source is rejected and returns nullptr.
 */
DatabaseResult DatabaseResult_1(ChunkedList source) {
    return DatabaseResult_2(source, false);
}

/** Allocates a cursor and optionally owns only its row-pointer list container. */
DatabaseResult DatabaseResult_2(ChunkedList source, bool ownsSource) {
    if (!source.pointer || source.pointer == FREED) {
        THROW("DatabaseResult_2: null row source");
        return DatabaseResult_null();
    }
    DatabaseResult self = DatabaseResult_0();
    if (!self.pointer)
        return DatabaseResult_null();
    DatabaseResult_setRows(self, source);
    DatabaseResult_setCount(self, ChunkedList_size(source));
    DatabaseResult_setOwnsRows(self, ownsSource ? 1u : 0u);
    return self;
}

/**
 * Releases the cursor and its list container only when ownsRows is set; row
 * values are always borrowed.
 */
fn DatabaseResult_free(DatabaseResult *self) {
    if (!self)
        return;
    DatabaseResult h = *self;
    if (!h.pointer || h.pointer == FREED)
        return;
    if (DatabaseResult_ownsRows(h) != 0u) {
        ChunkedList rows = DatabaseResult_rows(h);
        if (rows.pointer && rows.pointer != FREED)
            (discard) ChunkedList_free(rows);
    }
    (discard) Object_free(*self);
}

/** CORE FUNCTIONS */

/**
 * Returns the allocation's runtime type id, or zero for a null result.
 */
u64 DatabaseResult_kind(DatabaseResult self) {
    if (!self.pointer || self.pointer == FREED)
        return 0u;
    return Memory_type(self.pointer);
}

/**
 * Reports whether a non-null result allocation has the requested type id.
 */
bool DatabaseResult_check(DatabaseResult self, u64 typeId) {
    if (!self.pointer || self.pointer == FREED)
        return false;
    return Memory_type(self.pointer) == typeId;
}

/**
 * Writes the next snapshotted row pointer to outRow and advances on success;
 * returns false at exhaustion or for invalid/unavailable arguments without
 * changing the cursor or destination.
 */
bool DatabaseResult_next(DatabaseResult self, any *outRow) {
    if (!self.pointer || self.pointer == FREED || outRow == nullptr)
        return false;
    ChunkedList rows = DatabaseResult_rows(self);
    if (!rows.pointer || rows.pointer == FREED)
        return false;
    u32 index = DatabaseResult_cursor(self);
    if (index >= DatabaseResult_count(self))
        return false;
    u8 *slot = ChunkedList_slot(rows, index);
    if (slot == nullptr)
        return false;
    DatabaseResult_setCursor(self, index + 1u);
    *outRow = *(any*) slot;
    return true;
}

/**
 * Returns the row count captured at construction, or zero for nullptr.
 */
u32 DatabaseResult_count(DatabaseResult self) {
    DatabaseResultData *d = self.pointer;
    return (d && d != FREED) ? (*d).count : 0u;
}

/**
 * Returns the index of the next row to be read, or zero for nullptr.
 */
u32 DatabaseResult_position(DatabaseResult self) {
    return (self.pointer && self.pointer != FREED) ? DatabaseResult_cursor(self) : 0u;
}

/**
 * Resets a non-null cursor to the first row; a null cursor is ignored.
 */
fn DatabaseResult_rewind(DatabaseResult self) {
    if (self.pointer && self.pointer != FREED)
        DatabaseResult_setCursor(self, 0u);
}

/** STRING PROJECTIONS (the toString Law) */

/**
 * Formats a bounded cursor-position summary; null self formats as "nullptr"
 * and truncation is reported through outTruncated when supplied.
 */
fn DatabaseResult_toString(DatabaseResult self, utf8 *dest, bytes cap, bool *outTruncated) {
    if (outTruncated)
        *outTruncated = false;
    if (dest == nullptr || cap == 0u)
        return;
    if (!self.pointer || self.pointer == FREED) {
        snprintf(dest, cap, "nullptr");
        return;
    }
    i32 written = snprintf(dest, cap, "DatabaseResult(%u/%u)",
                           DatabaseResult_cursor(self), DatabaseResult_count(self));
    if (written < 0 || (bytes) written >= cap) {
        if (outTruncated)
            *outTruncated = true;
    }
}

/**
 * Formats the cursor's own fields into a bounded structure summary; null self
 * formats as "nullptr" and truncation is reported when possible.
 */
fn DatabaseResult_toStringStruct(DatabaseResult self, utf8 *dest, bytes cap, bool *outTruncated) {
    if (outTruncated)
        *outTruncated = false;
    if (dest == nullptr || cap == 0u)
        return;
    if (!self.pointer || self.pointer == FREED) {
        snprintf(dest, cap, "nullptr");
        return;
    }
    i32 written = snprintf(dest, cap,
        "DatabaseResult { rows=0x%llx, count=%u, cursor=%u, ownsRows=%u }",
        (u64) (pointer) DatabaseResult_rows(self).pointer, DatabaseResult_count(self),
        DatabaseResult_cursor(self), DatabaseResult_ownsRows(self));
    if (written < 0 || (bytes) written >= cap) {
        if (outTruncated)
            *outTruncated = true;
    }
}
