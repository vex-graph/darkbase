#ifndef DARKBASE_DATABASE_DATABASE_RESULT_H
#define DARKBASE_DATABASE_DATABASE_RESULT_H

#include "vex.h"
#include "struct/chunked_list.h"

/**
 * database/database_result.h, the DatabaseResult row cursor.
 *
 * A DatabaseResult walks a row-pointer list with an index cursor. Ordinary
 * select results borrow the Database's list; structured query results own only
 * their temporary list container. In both cases row values are borrowed and
 * next() returns the matched pointer. Cold path only. Free results before the
 * Database and do not mutate a borrowed source concurrently.
 */

/**
 * ChunkedList rows - borrowed rows, or an owned list of borrowed row pointers
 * u32 count         - published rows snapshotted at construction
 * u32 cursor        - index of the next row to hand out
 * u32 ownsRows      - owns list storage only; never owns the row pointers
 */
;;CLASSNAME("DatabaseResult")
CLASS(DatabaseResult) {
    ChunkedList rows;
    u32 count;
    u32 cursor;
    u32 ownsRows;
};

static inline DatabaseResult DatabaseResult_null()
{
    DatabaseResult out;
    out.id = 0;
    out.pointer = nullptr;
    return out;
}


/**
 * --- Constructors ---
 * _0() is the empty cursor (no source, exhausted). _1(source) borrows the row
 * list; null source returns nullptr (cold rejection). Arena-allocated.
 */
DatabaseResult DatabaseResult_0();
DatabaseResult DatabaseResult_1(ChunkedList source);
/** _2(source, ownsSource) may own the list container, never the row values. */
DatabaseResult DatabaseResult_2(ChunkedList source, bool ownsSource);
#define DatabaseResult(...) CONSTRUCTOR_DISPATCH(DatabaseResult, __VA_ARGS__)

/**
 * Release an arena-allocated result and its list container only when ownsRows is
 * set. Row values are always borrowed.
 */
fn DatabaseResult_free(DatabaseResult *self);

u64 DatabaseResult_kind(DatabaseResult self);
bool DatabaseResult_check(DatabaseResult self, u64 typeId);

/**
 * --- Core functions ---
 * Advance and write the next row pointer into outRow (dest-last). False at the
 * end of the result or on a null argument; outRow is untouched on false.
 */
bool DatabaseResult_next(DatabaseResult self, any *outRow);
/** Rows snapshotted at construction. */
u32 DatabaseResult_count(DatabaseResult self);
/** Index of the next row (== consumed rows). */
u32 DatabaseResult_position(DatabaseResult self);
/** Reset the cursor to the first row. */
fn DatabaseResult_rewind(DatabaseResult self);

fn DatabaseResult_toString(DatabaseResult self, utf8 *dest, bytes cap, bool *outTruncated);
fn DatabaseResult_toStringStruct(DatabaseResult self, utf8 *dest, bytes cap, bool *outTruncated);

#endif
