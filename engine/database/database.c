/** database/database.c, the L2 Database: the entity/row switchboard. */

#include "vex.h"
#include "database/database.h"
#include "util/crc32.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "oop/darkbase_type.h"
#include "io/file/file.h"
#include "nio/mem.h"
#include "oop/darkbase_type.h"
#include "reflection/struct.h"
#include "re/primitive/vex-string.h"
#include "substrate/variable/variable_slot.h"
#include "store/store.h"
#include "nio/darkbase_memory.h"

;;FINAL
;;DECONSTRUCT
;;DEFINITION
/**
 * ============================================================================
 * DEFINITION: Database
 * ============================================================================
 * Database is the native vex store's in-memory switchboard and the R3 entry to
 * persistence. It registers reflection Structs as entities (tables) and binds
 * either caller-owned borrowed rows or Database-owned copies. This is the
 * "everything is a pointer" thesis applied to storage: an entity IS a Struct,
 * its columns ARE Fields (behavior + physical layout), a row is addressed by a
 * stable pointer, and Database is the name  to  entity  to  rows index.
 *
 * The entity registry is a never-moved ChunkedList of private DbEntity slot
 * records (name, borrowed schema, per-entity row list). Each row list is a
 * ChunkedList of any with stable addresses, so a row pointer handed to a
 * DatabaseResult stays valid across growth until the Database is freed.
 *
 * Each entity has one ownership mode: borrowed rows from Database_insert, or
 * individually Memory_alloc'd rows from Database_insertOwned/Database_load.
 * The latter two share one canonical row type and Database_free releases them.
 * Cold rejections (null/illegal name, duplicate, absent) are recorded on the
 * instance and reported once through THROW (the Cold-Strict, Hot-Minimal
 * Validation Law; the THROW Law). The class is owner-affine: one writer at a
 * time; a caller excludes concurrent mutation while a DatabaseResult walks.
 *
 * Lifetime: arena-allocated (a constructor result). Database_free releases the
 * per-entity row lists and the registry, then the block; borrowed rows and
 * schemas are never freed here. Cold path only for the reflective name lookups
 * (the Cold-Only Reflection Law): consumers that need a bind repeatedly resolve
 * once and hold the index/slot.
 * ============================================================================
 */

;;OVERVIEW
/**
 * ============================================================================
 * CLASS: Database (database/database.c)
 * ============================================================================
 * the L2 Database entity/row switchboard.
 *
 * STRUCT FIELDS (Mirroring database/database.h):
 * ----------------------------------------------------------------------------
 *   Database {
 *     ChunkedList entities;           // DbEntity rows
 *     u32 chunkBytes;             // leaf budget for per-entity row lists
 *     i32 lastCode;                // last DATABASE_* code
 *     utf8 lastError[DB_ERROR_MESSAGE_MAX]; // last rejection text
 *   }
 *
 * PRIVATE HELPERS (kept file-local, pure logic):
 *   findEntity(self, folded)   // linear name lookup over the entity rows (static)
 *   recordError(self, code, message) // store the last result + text (static)
 *   indexDrop(entity)          // release the index records (static)
 *   indexInvalidate(entity)    // stale-mark after a row-list replacement (static)
 *   indexAt/indexSwap/indexSiftDown/indexSort(records) // heapsort by key (static)
 *   indexRebuild(self, entity) // rebuild the key-sorted records (static)
 *   resolveField(entity, name) // resolve a field name to its span, by value (static)
 *
 * SLOT RECORD (owned by Database, behaviorless; all behavior hangs off Database):
 *   DbEntity {
 *     utf8 name[24];        // folded entity name (atom grammar)
 *     u32 owned;       // 1 = every row is Database-owned
 *     u32 pad;         // explicit padding
 *     Struct *schema;       // borrowed reflection layout (the entity)
 *     ChunkedList rows;    // row pointers (any); stable addresses
 *     utf8 indexField[24];  // folded indexed field name ("" = no index declared)
 *     u32 indexOffset; // in-row byte offset of the indexed span
 *     u32 indexDirty;  // 1 = the row list changed since the last rebuild
 *     ChunkedList indexRecords; // DbIndexRecord rows, key-sorted
 *   }
 * PRIVATE HELPER RECORD:
 *   DbIndexRecord {
 *     i32 key;   // indexed int32 value admitted from the row bytes
 *     u32 pad;  // explicit padding
 *     any row;     // borrowed bound row carrying that value
 *   }
 *   DbFieldSpan {
 *     i32 code;  // DATABASE_OK, or the rejection code
 *     Field *field;  // borrowed matched Field (null unless code is DATABASE_OK)
 *     u32 offset, size; // resolved in-row span of the requested field
 *   }
 *   DbLoadStage {
 *     DbEntity *entity;       // target untouched entity during staged loading
 *     ChunkedList rows;      // temporary complete owned-row list
 *     ChunkedList indexRecords; // persisted records re-pointed at the staged rows
 *     utf8 indexField[24];    // persisted index definition
 *     u32 indexOffset;
 *   }
 *   DatabaseStoreRoot {
 *     utf8 magic[8]; u32 version, firstPage; u64 length;
 *     u32 crc, reserved; // snapshot publication root, 32 Bytes
 *   }
 *   DatabaseStoreLink {
 *     u32 nextPage, chunkBytes; u64 offset;
 *     // linked data chunk; offsets must be contiguous while loading
 *   }
 *   DatabaseStoreCatalog { utf8 magic[8]; u32 version, entityCount }
 *     catalog byte-stream header (version 2 adds the persisted index section).
 *   DatabaseStoreEntity { utf8 name[24]; u32 stride, rowCount;
 *                         utf8 indexField[24]; u32 indexOffset, indexCount }
 *     one reflected entity descriptor followed by its raw row bytes and then its
 *     indexCount DatabaseStoreIndexRecord entries.
 *   DatabaseStoreIndexRecord { i32 key; u32 rowIndex }
 *     one persisted index record: the key and the row position carrying it.
 *
 * PRIVATE HELPERS (persistence, pure logic):
 *   writeAll(file, src, length)             // i16-write-safe (static)
 *   readAll(file, dest, length)             // i16-read-safe (static)
 *   syncFile(file)                          // sync mapped file data (static)
 *   loadPayload(self, bytes, len, count)         // validate snapshot records (static)
 *   loadCommit(self, bytes, len, count)          // stage rows then publish atomically (static)
 *   freeOwnedRows(rows)                          // free staged owned copies (static)
 *   databaseStoreCatalogBytes(self, outLength)   // serialize catalog + rows + index (static)
 *   databaseStoreReadRoot(store, pageBytes, outRoot) // validate root page (static)
 *   databaseStoreEnsureRoot(store)               // seed/validate page id 1 (static)
 *   databaseStoreLoadCommit(self, bytes, length)  // stage and publish rows atomically (static)
 *
 * FUNCTION REGISTRY:
 * ----------------------------------------------------------------------------
 * Public Constructors: (.h) Database_0(), _1(chunkBytes), _init, _free
 * Public Core Functions: (.h) _kind, _check, _define, _entityIndex, _entityCount,
 *                             _schema, _insert, _insertOwned, _row, _count, _select,
 *                             _queryEqual, _queryInt32Range, _indexBuild, _indexed
 *                             _fieldSpan
 * Public Persistence: (.h) _save, _load
 *                      _saveStore, _loadStore (caller-owned page Store)
 *   i32 Database_saveStore(Database self, Store store)
 *   i32 Database_loadStore(Database self, Store store)
 *   DatabaseCatalogEntry Database_storeCatalogEntry(Store store, u32 index)
 * Public Structured Query:
 *   DatabaseResult Database_queryEqual(Database self, string entity,
 *       string field, const_any value, bytes valueLength)
 *   DatabaseResult Database_queryInt32Range(Database self, string entity,
 *       string field, i32 minimum, i32 maximum)
 * Store catalog discovery returns a copied DatabaseCatalogEntry value; its
 * name/stride/count remain valid after Store close. A requested out-of-range
 * position returns DATABASE_ABSENT and a cold diagnostic.
 * Public Diagnostics: (.h) _errorCode, _lastError, _errorText
 * Public String Projections: (.h) _toString / _toStringStruct
 * CONTRACT: schemas and borrowed rows outlive Database; owned rows are copied
 * at exact Struct.size and freed once by Database_free. An entity cannot mix
 * ownership modes. Load stages all owned rows before publishing any entity;
 * rejection preserves every target row list and ownership flag.
 * Page-store snapshot publication is one root-page write after all chained data
 * pages commit. This v1 bridge is owner-affine and retains old pages; it is not
 * multi-page transactions, indexing, or journal recycling. A failed data-chain
 * write leaves the prior root intact; uncertain root-commit failure requires
 * Store close/reopen before further use.
 * queryEqual validates one reflected Field span and scans rows for exact byte
 * equality. It allocates an owned pointer-list container, borrows matched rows,
 * and returns no numeric coercion, ordering, planner or persistent index.
 * queryInt32Range admits an exact i32 byte span and interprets those bytes
 * as native i32 values with inclusive signed comparisons. It uses the
 * entity's declared int32 index when one covers the field and scans otherwise,
 * returning the same matches either way (key order when indexed).
 * indexBuild admits only a REFLECT_FIELD_INDEXED span of exactly i32 width:
 * the records are an in-memory key-sorted array of borrowed row pointers,
 * refreshed after a row-list change and never persisted. The indexed field of a
 * bound row must not be mutated in place while an index exists.
 * ============================================================================
 */



;;GETTER
static inline ChunkedList Database_entities(Database self)
{
    DatabaseData *d = self.pointer;
    return (*d).entities;
}
;;SETTER
static inline fn Database_setEntities(Database self, ChunkedList entities)
{
    DatabaseData *d = self.pointer;
    (*d).entities = entities;
}
;;GETTER
static inline u32 Database_chunkBytes(Database self)
{
    DatabaseData *d = self.pointer;
    return (*d).chunkBytes;
}
;;SETTER
static inline fn Database_setChunkBytes(Database self, u32 chunkBytes)
{
    DatabaseData *d = self.pointer;
    (*d).chunkBytes = chunkBytes;
}
;;GETTER
static inline i32 Database_lastCode(Database self)
{
    DatabaseData *d = self.pointer;
    return (*d).lastCode;
}
;;SETTER
static inline fn Database_setLastCode(Database self, i32 code)
{
    DatabaseData *d = self.pointer;
    (*d).lastCode = code;
}
;;GETTER
static inline string Database_lastErrorText(Database self)
{
    DatabaseData *d = self.pointer;
    return (*d).lastError;
}
;;GETTER
static inline utf8 *Database_lastErrorMut(Database self)
{
    DatabaseData *d = self.pointer;
    return (*d).lastError;
}
;;GETTER
static inline string DbEntity_name(const DbEntity *e)
{
    return (*e).name;
}
;;GETTER
static inline utf8 *DbEntity_nameMut(DbEntity *e)
{
    return (*e).name;
}
;;GETTER
static inline u32 DbEntity_owned(const DbEntity *e)
{
    return (*e).owned;
}
;;SETTER
static inline fn DbEntity_setOwned(DbEntity *e, u32 owned)
{
    (*e).owned = owned;
}
;;GETTER
static inline Struct *DbEntity_schema(const DbEntity *e)
{
    return (*e).schema;
}
;;SETTER
static inline fn DbEntity_setSchema(DbEntity *e, Struct *schema)
{
    (*e).schema = schema;
}
;;GETTER
static inline ChunkedList DbEntity_rows(const DbEntity *e)
{
    return (*e).rows;
}
;;SETTER
static inline fn DbEntity_setRows(DbEntity *e, ChunkedList rows)
{
    (*e).rows = rows;
}
;;GETTER
static inline string DbEntity_indexField(const DbEntity *e)
{
    return (*e).indexField;
}
;;GETTER
static inline utf8 *DbEntity_indexFieldMut(DbEntity *e)
{
    return (*e).indexField;
}
;;GETTER
static inline u32 DbEntity_indexOffset(const DbEntity *e)
{
    return (*e).indexOffset;
}
;;SETTER
static inline fn DbEntity_setIndexOffset(DbEntity *e, u32 offset)
{
    (*e).indexOffset = offset;
}
;;GETTER
static inline u32 DbEntity_indexDirty(const DbEntity *e)
{
    return (*e).indexDirty;
}
;;SETTER
static inline fn DbEntity_setIndexDirty(DbEntity *e, u32 dirty)
{
    (*e).indexDirty = dirty;
}
;;GETTER
static inline ChunkedList DbEntity_indexRecords(const DbEntity *e)
{
    return (*e).indexRecords;
}
;;SETTER
static inline fn DbEntity_setIndexRecords(DbEntity *e, ChunkedList records)
{
    (*e).indexRecords = records;
}
;;GETTER
static inline i32 DbIndexRecord_key(const DbIndexRecord *r)
{
    return (*r).key;
}
;;SETTER
static inline fn DbIndexRecord_setKey(DbIndexRecord *r, i32 key)
{
    (*r).key = key;
}
;;GETTER
static inline u32 DbIndexRecord_rowIndex(const DbIndexRecord *r)
{
    return (*r).rowIndex;
}
;;SETTER
static inline fn DbIndexRecord_setRowIndex(DbIndexRecord *r, u32 idx)
{
    (*r).rowIndex = idx;
}
;;GETTER
static inline any DbIndexRecord_row(const DbIndexRecord *r)
{
    return (*r).row;
}
;;SETTER
static inline fn DbIndexRecord_setRow(DbIndexRecord *r, any row)
{
    (*r).row = row;
}

/** PRIVATE HELPERS */

/**
 * Stores the latest error code and bounded message when the Database exists.
 * A null message clears the stored text; a null Database is ignored.
 */
static fn recordError(Database self, i32 code, string message) {
    if (!self.pointer || self.pointer == FREED)
        return;
    Database_setLastCode(self, code);
    utf8 *err = Database_lastErrorMut(self);
    if (message == nullptr) {
        err[0] = '\0';
        return;
    }
    bytes len = strlen(message);
    bytes cap = sizeof(((DatabaseData) {0}).lastError);
    bytes copy = len < cap - 1u ? len : cap - 1u;
    memcpy(err, message, copy);
    err[copy] = '\0';
}

/**
 * Finds an entity by its already-folded name, returning its registry index or
 * -1 when the inputs, registry, or matching entity are absent.
 */
static i32 findEntity(Database self, string folded) {
    ChunkedList entities = (!self.pointer || self.pointer == FREED) ? ChunkedList_zero() : Database_entities(self);
    if (!self.pointer || self.pointer == FREED || folded == nullptr || (!entities.pointer || entities.pointer == FREED))
        return -1;
    u32 n = ChunkedList_size(entities);
    for (u32 i = 0u; i < n; i++) {
        DbEntity *entity = (DbEntity*) ChunkedList_slot(entities, i);
        if (entity != nullptr && string_equals(DbEntity_name(entity), folded))
            return (i32) i;
    }
    return -1;
}

/**
 * --- In-memory int32 index (cold path; the Data-Oriented Storage Law) ---
 * The index is a key-sorted array of borrowed row pointers layered over the
 * entity's row list. Rows are append-only, so a row-list change only ever needs
 * a refresh: inserts mark the records stale and the next query rebuilds them,
 * which keeps the admission path allocation-free and free of partial state.
 */

/** Release an entity's index records, leaving no index behind. */
static fn indexDrop(DbEntity *entity) {
    if (entity == nullptr)
        return;
    ChunkedList records = DbEntity_indexRecords(entity);
    if ((!records.pointer || records.pointer == FREED))
        return;
    (discard) ChunkedList_free(records);
    DbEntity_setIndexRecords(entity, ChunkedList_zero());
}

/** Invalidate the records after the row list changed, keeping the definition. */
static fn indexInvalidate(DbEntity *entity) {
    if (entity == nullptr || DbEntity_indexField(entity)[0] == '\0')
        return;
    indexDrop(entity);
    DbEntity_setIndexDirty(entity, 1u);
}

/** Borrow one record (slot(i) resolves for every i below the list's size). */
static DbIndexRecord *indexAt(ChunkedList records, u32 index) {
    return (DbIndexRecord*) ChunkedList_slot(records, index);
}

/** Exchange two index records in place. */
static fn indexSwap(ChunkedList records, u32 a, u32 b) {
    DbIndexRecord *ra = indexAt(records, a);
    DbIndexRecord *rb = indexAt(records, b);
    DbIndexRecord kept = *ra;
    *ra = *rb;
    *rb = kept;
}

/** Restore the max-heap property below root: heapsort's only primitive. */
static fn indexSiftDown(ChunkedList records, u32 root, u32 count) {
    while (root * 2u + 1u < count) {
        u32 child = root * 2u + 1u;
        if (child + 1u < count &&
            DbIndexRecord_key(indexAt(records, child + 1u)) > DbIndexRecord_key(indexAt(records, child)))
            child++;
        if (DbIndexRecord_key(indexAt(records, root)) >= DbIndexRecord_key(indexAt(records, child)))
            return;
        indexSwap(records, root, child);
        root = child;
    }
}

/** Heapsort the records by key: O(n log n), one list, no extra allocation. */
static fn indexSort(ChunkedList records) {
    u32 count = ChunkedList_size(records);
    for (u32 start = count / 2u; start > 0u; start--)
        indexSiftDown(records, start - 1u, count);
    for (u32 end = count - 1u; end > 0u; end--) {
        indexSwap(records, 0u, end);
        indexSiftDown(records, 0u, end);
    }
}

/** Rebuild the key-sorted records from the live row list (cold path only). */
static bool indexRebuild(Database self, DbEntity *entity) {
    indexDrop(entity);
    ChunkedList rows = DbEntity_rows(entity);
    u32 count = ChunkedList_size(rows);
    ChunkedList records = ChunkedList_3(ID_DB_DATABASE_ROW,
        (u32) sizeof(DbIndexRecord), Database_chunkBytes(self));
    if ((!records.pointer || records.pointer == FREED))
        return false;
    u32 offset = DbEntity_indexOffset(entity);
    for (u32 i = 0u; i < count; i++) {
        u8 *rowSlot = ChunkedList_slot(rows, i);
        any row = rowSlot == nullptr ? nullptr : *((any*) rowSlot);
        u8 *slot = row == nullptr ? nullptr : ChunkedList_addSlot(records);
        if (slot == nullptr) {
            (discard) ChunkedList_free(records);
            return false;
        }
        DbIndexRecord *record = (DbIndexRecord*) slot;
        i32 key = 0;
        memcpy(&key, (const u8*) row + offset, sizeof(key));
        DbIndexRecord_setKey(record, key);
        DbIndexRecord_setRowIndex(record, i);
        DbIndexRecord_setRow(record, row);
    }
    indexSort(records);
    DbEntity_setIndexRecords(entity, records);
    DbEntity_setIndexDirty(entity, 0u);
    return true;
}

/** Resolve one requested field name to its span within the entity's schema. */
static DbFieldSpan resolveField(const DbEntity *entity, string fieldName) {
    DbFieldSpan span = { DATABASE_ABSENT, nullptr, 0u, 0u };
    Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
    if (entity == nullptr || schema == nullptr)
        return span;
    utf8 folded[REFLECT_FIELD_NAME_BYTES];
    if (fieldName == nullptr || !VariableSlot_foldName(fieldName, folded)) {
        span.code = DATABASE_INVALID;
        return span;
    }
    Field *matched = nullptr;
    u32 fieldCount = Struct_count(schema);
    for (u32 i = 0u; i < fieldCount; i++) {
        Field *candidate = Struct_get(schema, i);
        string candidateName = Field_getName(candidate);
        utf8 candidateFolded[REFLECT_FIELD_NAME_BYTES];
        if (candidateName != nullptr &&
            VariableSlot_foldName(candidateName, candidateFolded) &&
            string_equals(candidateFolded, folded)) {
            if (matched != nullptr) {
                span.code = DATABASE_INVALID;
                return span;
            }
            matched = candidate;
        }
    }
    if (matched == nullptr)
        return span;
    span.code = DATABASE_OK;
    span.field = matched;
    span.offset = Field_getOffset(matched);
    span.size = Field_getSize(matched);
    return span;
}

/** CONSTRUCTORS */

/**
 * Initializes caller-provided storage and its entity registry. A zero or too-
 * small chunk budget selects the default; failure returns false.
 */
bool Database_init(Database self, u32 chunkBytes) {
    DatabaseData *d = self.pointer;
    if (!d || d == FREED)
        return false;
    memset(d, 0, sizeof(*d));
    u32 budget = chunkBytes == 0u ? VEX_CHUNKED_BYTES_DEFAULT : chunkBytes;
    if (budget < 16u)
        budget = VEX_CHUNKED_BYTES_DEFAULT;
    ChunkedList entities = ChunkedList_3(ID_DB_DATABASE, (u32) sizeof(DbEntity), budget);
    if ((!entities.pointer || entities.pointer == FREED))
        return false;
    Database_setEntities(self, entities);
    Database_setChunkBytes(self, budget);
    Database_setLastCode(self, DATABASE_OK);
    Database_lastErrorMut(self)[0] = '\0';
    return true;
}

/**
 * Allocates and initializes a Database using the requested per-entity chunk
 * budget, returning nullptr if allocation or initialization fails.
 */
Database Database_1(u32 chunkBytes) {
    DatabaseData *d = (DatabaseData*) MemoryArena_alloc(Darkbase_arena(), TYPE_DB_DATABASE_SINGLETON, sizeof(DatabaseData));
    if (d == nullptr)
        return Database_null();
    Database self = Database_null();
    self.id = TYPE_DB_DATABASE_SINGLETON;
    self.pointer = d;
    if (!Database_init(self, chunkBytes)) {
        (discard) Object_free(self);
        return Database_null();
    }
    return self;
}

/**
 * Allocates and initializes a Database with the default chunk budget.
 */
Database Database_0() {
    return Database_1(VEX_CHUNKED_BYTES_DEFAULT);
}

/**
 * Releases entity row lists and the Database allocation; only rows loaded from
 * persistence are owned and freed, while schemas and live rows are borrowed.
 */
fn Database_free(Database *self) {
    if (!self)
        return;
    Database h = *self;
    if (!h.pointer || h.pointer == FREED)
        return;
    ChunkedList entities = Database_entities(h);
    if (entities.pointer && entities.pointer != FREED) {
        u32 n = ChunkedList_size(entities);
        for (u32 i = 0u; i < n; i++) {
            DbEntity *entity = (DbEntity*) ChunkedList_slot(entities, i);
            ChunkedList rowsList = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
            if (entity == nullptr || !rowsList.pointer || rowsList.pointer == FREED)
                continue;
            if (DbEntity_owned(entity) != 0u) {
                u32 rows = ChunkedList_size(rowsList);
                for (u32 r = 0u; r < rows; r++) {
                    u8 *slot = ChunkedList_slot(rowsList, r);
                    if (slot != nullptr)
                        (discard) MemoryArena_free(Darkbase_arena(), *(any*) slot);
                }
            }
            indexDrop(entity);
            (discard) ChunkedList_free(rowsList);
        }
        (discard) ChunkedList_free(entities);
        Database_setEntities(h, ChunkedList_zero());
    }
    (discard) Object_free(*self);
}

/** CORE FUNCTIONS */

/**
 * Returns the allocation's runtime type id, or zero for a null Database.
 */
u64 Database_kind(Database self) {
    if (!self.pointer || self.pointer == FREED)
        return 0u;
    return Memory_type(self.pointer);
}

/**
 * Reports whether a non-null Database allocation has the requested type id.
 */
bool Database_check(Database self, u64 typeId) {
    if (!self.pointer || self.pointer == FREED)
        return false;
    return Memory_type(self.pointer) == typeId;
}

/**
 * Registers a borrowed reflection schema under its folded name and creates an
 * empty row list. Returns its index, or -1 with a recorded/reported error.
 */
i32 Database_define(Database self, Struct *schema) {
    if (!self.pointer || self.pointer == FREED || schema == nullptr) {
        recordError(self, DATABASE_INVALID, "define: null database or schema");
        THROW("Database_define: null database or schema");
        return -1;
    }
    string name = Struct_getName(schema);
    if (name == nullptr) {
        recordError(self, DATABASE_INVALID, "define: schema has no valid name");
        THROW("Database_define: schema has no valid name");
        return -1;
    }
    utf8 folded[DB_ENTITY_NAME_BYTES];
    if (!VariableSlot_foldName(name, folded)) {
        recordError(self, DATABASE_INVALID, "define: illegal entity name");
        THROW("Database_define: illegal entity name");
        return -1;
    }
    if (findEntity(self, folded) >= 0) {
        recordError(self, DATABASE_DUPLICATE, "define: entity already registered");
        THROW("Database_define: duplicate entity");
        return -1;
    }
    ChunkedList entities = Database_entities(self);
    u8 *slot = ChunkedList_addSlot(entities);
    if (slot == nullptr) {
        recordError(self, DATABASE_EXHAUSTED, "define: entity allocation failed");
        THROW("Database_define: entity allocation failed");
        return -1;
    }
    DbEntity *entity = (DbEntity*) slot;
    memcpy(DbEntity_nameMut(entity), folded, strlen(folded) + 1u);
    DbEntity_setSchema(entity, schema);
    ChunkedList rows = ChunkedList_3(ID_DB_DATABASE_ROW, (u32) sizeof(any), Database_chunkBytes(self));
    DbEntity_setRows(entity, rows);
    if ((!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_EXHAUSTED, "define: row list allocation failed");
        THROW("Database_define: row list allocation failed");
        return -1;
    }
    DbEntity_indexFieldMut(entity)[0] = '\0';
    DbEntity_setIndexOffset(entity, 0u);
    DbEntity_setIndexDirty(entity, 0u);
    DbEntity_setIndexRecords(entity, ChunkedList_zero());
    recordError(self, DATABASE_OK, "");
    return (i32) (ChunkedList_size(entities) - 1u);
}

/**
 * Resolves a valid entity name to its registry index, or returns -1 when the
 * Database/name is null, malformed, or not registered.
 */
i32 Database_entityIndex(Database self, string entity) {
    if (!self.pointer || self.pointer == FREED || entity == nullptr)
        return -1;
    utf8 folded[DB_ENTITY_NAME_BYTES];
    if (!VariableSlot_foldName(entity, folded))
        return -1;
    return findEntity(self, folded);
}

/**
 * Returns the number of registered entities, or zero for an unavailable
 * registry.
 */
u32 Database_entityCount(Database self) {
    ChunkedList entities = (!self.pointer || self.pointer == FREED) ? ChunkedList_zero() : Database_entities(self);
    if ((!entities.pointer || entities.pointer == FREED))
        return 0u;
    return ChunkedList_size(entities);
}

/**
 * Returns the borrowed schema for a registered entity, or nullptr if lookup
 * fails.
 */
Struct *Database_schema(Database self, string entity) {
    i32 index = Database_entityIndex(self, entity);
    if (index < 0)
        return nullptr;
    DbEntity *row = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) index);
    return row ? DbEntity_schema(row) : nullptr;
}

/**
 * Binds a caller-owned row pointer to a live entity and returns its row index.
 * Rejections leave the row unbound and return -1 with a recorded error.
 */
i32 Database_insert(Database self, string entity, any row) {
    if (!self.pointer || self.pointer == FREED || entity == nullptr || row == nullptr) {
        recordError(self, DATABASE_INVALID, "insert: null argument");
        THROW("Database_insert: null argument");
        return -1;
    }
    utf8 folded[DB_ENTITY_NAME_BYTES];
    if (!VariableSlot_foldName(entity, folded)) {
        recordError(self, DATABASE_INVALID, "insert: illegal entity name");
        THROW("Database_insert: illegal entity name");
        return -1;
    }
    i32 index = findEntity(self, folded);
    if (index < 0) {
        recordError(self, DATABASE_ABSENT, "insert: no such entity");
        THROW("Database_insert: no such entity");
        return -1;
    }
    DbEntity *target = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) index);
    ChunkedList rows = target == nullptr ? ChunkedList_zero() : DbEntity_rows(target);
    if (target == nullptr || (!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "insert: entity unavailable");
        THROW("Database_insert: entity unavailable");
        return -1;
    }
    if (DbEntity_owned(target) != 0u) {
        recordError(self, DATABASE_INVALID, "insert: entity holds loaded rows");
        THROW("Database_insert: cannot bind a live row into a file-loaded entity");
        return -1;
    }
    u8 *slot = ChunkedList_addSlot(rows);
    if (slot == nullptr) {
        recordError(self, DATABASE_EXHAUSTED, "insert: row allocation failed");
        THROW("Database_insert: row allocation failed");
        return -1;
    }
    *((any*) slot) = row;
    DbEntity_setIndexDirty(target, 1u);
    recordError(self, DATABASE_OK, "");
    return (i32) (ChunkedList_size(rows) - 1u);
}

/**
 * Copies one exact-stride row into Database ownership. The entity must be empty
 * or already own all its rows; rejection frees any staged copy and preserves
 * both row count and ownership mode.
 */
i32 Database_insertOwned(Database self, string entity, const_any rowBytes,
                             bytes rowBytesLength) {
    if (!self.pointer || self.pointer == FREED || entity == nullptr || rowBytes == nullptr) {
        recordError(self, DATABASE_INVALID, "insertOwned: null argument");
        THROW("Database_insertOwned: null argument");
        return -1;
    }
    utf8 folded[DB_ENTITY_NAME_BYTES];
    if (!VariableSlot_foldName(entity, folded)) {
        recordError(self, DATABASE_INVALID, "insertOwned: illegal entity name");
        THROW("Database_insertOwned: illegal entity name");
        return -1;
    }
    i32 index = findEntity(self, folded);
    if (index < 0) {
        recordError(self, DATABASE_ABSENT, "insertOwned: no such entity");
        THROW("Database_insertOwned: no such entity");
        return -1;
    }
    DbEntity *target = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) index);
    Struct *schema = target == nullptr ? nullptr : DbEntity_schema(target);
    ChunkedList rows = target == nullptr ? ChunkedList_zero() : DbEntity_rows(target);
    if (target == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "insertOwned: entity unavailable");
        THROW("Database_insertOwned: entity unavailable");
        return -1;
    }
    u32 stride = Struct_getSize(schema);
    if (stride == 0u || rowBytesLength != (bytes) stride) {
        recordError(self, DATABASE_INVALID, "insertOwned: row length must equal schema stride");
        THROW("Database_insertOwned: row length does not equal schema stride");
        return -1;
    }
    u32 count = ChunkedList_size(rows);
    if (DbEntity_owned(target) == 0u && count != 0u) {
        recordError(self, DATABASE_INVALID, "insertOwned: entity already has borrowed rows");
        THROW("Database_insertOwned: cannot mix borrowed and owned rows");
        return -1;
    }
    any copy = MemoryArena_alloc(Darkbase_arena(), TYPE_DB_DATABASE_ROW_SINGLETON, rowBytesLength);
    if (copy == nullptr) {
        recordError(self, DATABASE_EXHAUSTED, "insertOwned: row allocation failed");
        THROW("Database_insertOwned: row allocation failed");
        return -1;
    }
    memcpy(copy, rowBytes, rowBytesLength);
    u8 *slot = ChunkedList_addSlot(rows);
    if (slot == nullptr) {
        (discard) MemoryArena_free(Darkbase_arena(), copy);
        recordError(self, DATABASE_EXHAUSTED, "insertOwned: row-list allocation failed");
        THROW("Database_insertOwned: row-list allocation failed");
        return -1;
    }
    *((any*) slot) = copy;
    DbEntity_setOwned(target, 1u);
    DbEntity_setIndexDirty(target, 1u);
    recordError(self, DATABASE_OK, "");
    return (i32) (ChunkedList_size(rows) - 1u);
}

/**
 * Returns the borrowed row pointer at an entity's index, or nullptr when the
 * entity, row list, index, or stored pointer is unavailable.
 */
any Database_row(Database self, string entity, u32 index) {
    i32 e = Database_entityIndex(self, entity);
    if (e < 0)
        return nullptr;
    DbEntity *target = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) e);
    ChunkedList rows = target == nullptr ? ChunkedList_zero() : DbEntity_rows(target);
    if (!rows.pointer || rows.pointer == FREED)
        return nullptr;
    u8 *slot = ChunkedList_slot(rows, index);
    return slot ? *((any*) slot) : nullptr;
}

/**
 * Returns the number of rows bound to an entity, or zero when lookup fails.
 */
u32 Database_count(Database self, string entity) {
    i32 e = Database_entityIndex(self, entity);
    if (e < 0)
        return 0u;
    DbEntity *target = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) e);
    ChunkedList rows = target == nullptr ? ChunkedList_zero() : DbEntity_rows(target);
    return (rows.pointer && rows.pointer != FREED) ? ChunkedList_size(rows) : 0u;
}

/**
 * Creates a cursor over an entity's current row list; absent/unavailable
 * entities return nullptr and update the Database error state.
 */
DatabaseResult Database_select(Database self, string entity) {
    i32 e = Database_entityIndex(self, entity);
    if (e < 0) {
        recordError(self, DATABASE_ABSENT, "select: no such entity");
        THROW("Database_select: no such entity");
        return DatabaseResult_null();
    }
    DbEntity *target = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) e);
    ChunkedList rows = target == nullptr ? ChunkedList_zero() : DbEntity_rows(target);
    if ((!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "select: entity unavailable");
        THROW("Database_select: entity unavailable");
        return DatabaseResult_null();
    }
    recordError(self, DATABASE_OK, "");
    return DatabaseResult_1(rows);
}

/** Returns a cold exact-byte equality cursor over one admitted reflected Field. */
DatabaseResult Database_queryEqual(Database self, string entityName,
                                    string fieldName, const_any value,
                                    bytes valueLength) {
    if (!self.pointer || self.pointer == FREED || entityName == nullptr || fieldName == nullptr ||
        value == nullptr || valueLength == 0u) {
        recordError(self, DATABASE_INVALID, "queryEqual: null or empty argument");
        THROW("Database_queryEqual: null or empty argument");
        return DatabaseResult_null();
    }
    i32 entityIndex = Database_entityIndex(self, entityName);
    if (entityIndex < 0) {
        recordError(self, DATABASE_ABSENT, "queryEqual: no such entity");
        THROW("Database_queryEqual: no such entity");
        return DatabaseResult_null();
    }
    DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self),
                                                     (u32) entityIndex);
    Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
    ChunkedList rows = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
    if (entity == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "queryEqual: entity unavailable");
        THROW("Database_queryEqual: entity unavailable");
        return DatabaseResult_null();
    }
    utf8 foldedField[REFLECT_FIELD_NAME_BYTES];
    if (!VariableSlot_foldName(fieldName, foldedField)) {
        recordError(self, DATABASE_INVALID, "queryEqual: invalid field name");
        THROW("Database_queryEqual: invalid field name");
        return DatabaseResult_null();
    }
    Field *matched = nullptr;
    u32 fieldCount = Struct_count(schema);
    for (u32 i = 0u; i < fieldCount; i++) {
        Field *candidate = Struct_get(schema, i);
        string candidateName = Field_getName(candidate);
        utf8 candidateFolded[REFLECT_FIELD_NAME_BYTES];
        if (candidateName != nullptr &&
            VariableSlot_foldName(candidateName, candidateFolded) &&
            string_equals(candidateFolded, foldedField)) {
            if (matched != nullptr) {
                recordError(self, DATABASE_INVALID, "queryEqual: ambiguous field name");
                THROW("Database_queryEqual: ambiguous field name");
                return DatabaseResult_null();
            }
            matched = candidate;
        }
    }
    if (matched == nullptr) {
        recordError(self, DATABASE_ABSENT, "queryEqual: no such field");
        THROW("Database_queryEqual: no such field");
        return DatabaseResult_null();
    }
    u32 rowSize = Struct_getSize(schema);
    u32 offset = Field_getOffset(matched);
    u32 fieldSize = Field_getSize(matched);
    if (fieldSize == 0u || valueLength != fieldSize || offset > rowSize ||
        fieldSize > rowSize - offset) {
        recordError(self, DATABASE_INVALID, "queryEqual: field span or value size is invalid");
        THROW("Database_queryEqual: field span or value size is invalid");
        return DatabaseResult_null();
    }
    ChunkedList selected = ChunkedList_3(ID_DB_DATABASE_ROW,
        (u32) sizeof(any), Database_chunkBytes(self));
    if (!selected.pointer || selected.pointer == FREED) {
        recordError(self, DATABASE_EXHAUSTED, "queryEqual: result allocation failed");
        THROW("Database_queryEqual: result allocation failed");
        return DatabaseResult_null();
    }
    u32 rowCount = ChunkedList_size(rows);
    for (u32 i = 0u; i < rowCount; i++) {
        u8 *rowSlot = ChunkedList_slot(rows, i);
        any row = rowSlot == nullptr ? nullptr : *((any*) rowSlot);
        if (row == nullptr) {
            (discard) ChunkedList_free(selected);
            recordError(self, DATABASE_CORRUPT, "queryEqual: null row slot");
            THROW("Database_queryEqual: null row slot");
            return DatabaseResult_null();
        }
        if (memcmp((const u8*) row + offset, value, fieldSize) == 0) {
            u8 *selectedSlot = ChunkedList_addSlot(selected);
            if (selectedSlot == nullptr) {
                (discard) ChunkedList_free(selected);
                recordError(self, DATABASE_EXHAUSTED, "queryEqual: result growth failed");
                THROW("Database_queryEqual: result growth failed");
                return DatabaseResult_null();
            }
            *((any*) selectedSlot) = row;
        }
    }
    DatabaseResult result = DatabaseResult_2(selected, true);
    if ((!result.pointer || result.pointer == FREED)) {
        (discard) ChunkedList_free(selected);
        recordError(self, DATABASE_EXHAUSTED, "queryEqual: cursor allocation failed");
        THROW("Database_queryEqual: cursor allocation failed");
        return DatabaseResult_null();
    }
    recordError(self, DATABASE_OK, "");
    return result;
}

/** Inclusive signed range scan for one exactly typed reflected int32 field. */
DatabaseResult Database_queryInt32Range(Database self, string entityName,
                                         string fieldName, i32 minimum,
                                         i32 maximum) {
    if (!self.pointer || self.pointer == FREED || entityName == nullptr || fieldName == nullptr ||
        minimum > maximum) {
        recordError(self, DATABASE_INVALID, "queryInt32Range: invalid argument or range");
        THROW("Database_queryInt32Range: invalid argument or range");
        return DatabaseResult_null();
    }
    i32 entityIndex = Database_entityIndex(self, entityName);
    if (entityIndex < 0) {
        recordError(self, DATABASE_ABSENT, "queryInt32Range: no such entity");
        THROW("Database_queryInt32Range: no such entity");
        return DatabaseResult_null();
    }
    DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self),
                                                     (u32) entityIndex);
    Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
    ChunkedList rows = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
    if (entity == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "queryInt32Range: entity unavailable");
        THROW("Database_queryInt32Range: entity unavailable");
        return DatabaseResult_null();
    }
    utf8 foldedField[REFLECT_FIELD_NAME_BYTES];
    if (!VariableSlot_foldName(fieldName, foldedField)) {
        recordError(self, DATABASE_INVALID, "queryInt32Range: invalid field name");
        THROW("Database_queryInt32Range: invalid field name");
        return DatabaseResult_null();
    }
    Field *matched = nullptr;
    u32 fieldCount = Struct_count(schema);
    for (u32 i = 0u; i < fieldCount; i++) {
        Field *candidate = Struct_get(schema, i);
        string candidateName = Field_getName(candidate);
        utf8 candidateFolded[REFLECT_FIELD_NAME_BYTES];
        if (candidateName != nullptr &&
            VariableSlot_foldName(candidateName, candidateFolded) &&
            string_equals(candidateFolded, foldedField)) {
            if (matched != nullptr) {
                recordError(self, DATABASE_INVALID, "queryInt32Range: ambiguous field name");
                THROW("Database_queryInt32Range: ambiguous field name");
                return DatabaseResult_null();
            }
            matched = candidate;
        }
    }
    if (matched == nullptr) {
        recordError(self, DATABASE_ABSENT, "queryInt32Range: no such field");
        THROW("Database_queryInt32Range: no such field");
        return DatabaseResult_null();
    }
    u32 rowSize = Struct_getSize(schema);
    u32 offset = Field_getOffset(matched);
    u32 fieldSize = Field_getSize(matched);
    if (fieldSize != sizeof(i32) || offset > rowSize ||
        fieldSize > rowSize - offset) {
        recordError(self, DATABASE_INVALID, "queryInt32Range: field is not a valid int32 span");
        THROW("Database_queryInt32Range: field is not a valid int32 span");
        return DatabaseResult_null();
    }
    ChunkedList selected = ChunkedList_3(ID_DB_DATABASE_ROW,
        (u32) sizeof(any), Database_chunkBytes(self));
    if (!selected.pointer || selected.pointer == FREED) {
        recordError(self, DATABASE_EXHAUSTED, "queryInt32Range: result allocation failed");
        THROW("Database_queryInt32Range: result allocation failed");
        return DatabaseResult_null();
    }
    bool indexed = (DbEntity_indexRecords(entity).pointer && DbEntity_indexRecords(entity).pointer != FREED) &&
        DbEntity_indexField(entity)[0] != '\0' &&
        string_equals(DbEntity_indexField(entity), foldedField);
    if (indexed && DbEntity_indexDirty(entity) != 0u)
        indexed = indexRebuild(self, entity);
    if (indexed) {
        ChunkedList indexRecords = DbEntity_indexRecords(entity);
        u32 records = ChunkedList_size(indexRecords);
        u32 low = 0u;
        u32 high = records;
        while (low < high) {
            u32 mid = low + (high - low) / 2u;
            if (DbIndexRecord_key(indexAt(indexRecords, mid)) < minimum)
                low = mid + 1u;
            else
                high = mid;
        }
        for (u32 i = low; i < records; i++) {
            DbIndexRecord *record = indexAt(indexRecords, i);
            if (DbIndexRecord_key(record) > maximum)
                break;
            u8 *selectedSlot = ChunkedList_addSlot(selected);
            if (selectedSlot == nullptr) {
                (discard) ChunkedList_free(selected);
                recordError(self, DATABASE_EXHAUSTED, "queryInt32Range: result growth failed");
                THROW("Database_queryInt32Range: result growth failed");
                return DatabaseResult_null();
            }
            *((any*) selectedSlot) = DbIndexRecord_row(record);
        }
    } else {
        u32 rowCount = ChunkedList_size(rows);
        for (u32 i = 0u; i < rowCount; i++) {
            u8 *rowSlot = ChunkedList_slot(rows, i);
            any row = rowSlot == nullptr ? nullptr : *((any*) rowSlot);
            if (row == nullptr) {
                (discard) ChunkedList_free(selected);
                recordError(self, DATABASE_CORRUPT, "queryInt32Range: null row slot");
                THROW("Database_queryInt32Range: null row slot");
                return DatabaseResult_null();
            }
            i32 value = 0;
            memcpy(&value, (const u8*) row + offset, sizeof(value));
            if (value >= minimum && value <= maximum) {
                u8 *selectedSlot = ChunkedList_addSlot(selected);
                if (selectedSlot == nullptr) {
                    (discard) ChunkedList_free(selected);
                    recordError(self, DATABASE_EXHAUSTED, "queryInt32Range: result growth failed");
                    THROW("Database_queryInt32Range: result growth failed");
                    return DatabaseResult_null();
                }
                *((any*) selectedSlot) = row;
            }
        }
    }
    DatabaseResult result = DatabaseResult_2(selected, true);
    if ((!result.pointer || result.pointer == FREED)) {
        (discard) ChunkedList_free(selected);
        recordError(self, DATABASE_EXHAUSTED, "queryInt32Range: cursor allocation failed");
        THROW("Database_queryInt32Range: cursor allocation failed");
        return DatabaseResult_null();
    }
    recordError(self, DATABASE_OK, "");
    return result;
}

/** IN-MEMORY INTEGER INDEX */

/**
 * Declares and builds the int32 index for one field of an entity. The Field must
 * carry REFLECT_FIELD_INDEXED and span exactly sizeof(i32) inside the row
 * stride, so the index is opt-in per field per entity and the schema stays the
 * single declaration point. Cold path. The definition outlives a row-list
 * replacement (a load drops the records and the next query rebuilds them).
 */
i32 Database_indexBuild(Database self, string entityName, string fieldName) {
    if (!self.pointer || self.pointer == FREED || entityName == nullptr || fieldName == nullptr) {
        recordError(self, DATABASE_INVALID, "indexBuild: null or empty argument");
        THROW("Database_indexBuild: null or empty argument");
        return DATABASE_INVALID;
    }
    utf8 foldedEntity[DB_ENTITY_NAME_BYTES];
    utf8 foldedField[REFLECT_FIELD_NAME_BYTES];
    if (!VariableSlot_foldName(entityName, foldedEntity) ||
        !VariableSlot_foldName(fieldName, foldedField)) {
        recordError(self, DATABASE_INVALID, "indexBuild: invalid or unknown field");
        THROW("Database_indexBuild: invalid or unknown field");
        return DATABASE_INVALID;
    }
    i32 entityIndex = findEntity(self, foldedEntity);
    if (entityIndex < 0) {
        recordError(self, DATABASE_ABSENT, "indexBuild: no such entity");
        THROW("Database_indexBuild: no such entity");
        return DATABASE_ABSENT;
    }
    DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) entityIndex);
    Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
    if (entity == nullptr || schema == nullptr || (!DbEntity_rows(entity).pointer || DbEntity_rows(entity).pointer == FREED)) {
        recordError(self, DATABASE_ABSENT, "indexBuild: no such entity");
        THROW("Database_indexBuild: no such entity");
        return DATABASE_ABSENT;
    }
    DbFieldSpan span = resolveField(entity, fieldName);
    if (span.code != DATABASE_OK) {
        recordError(self, span.code, "indexBuild: invalid or unknown field");
        THROW("Database_indexBuild: invalid or unknown field");
        return span.code;
    }
    u32 rowSize = Struct_getSize(schema);
    if (!Field_isIndexed(span.field) || span.size != sizeof(i32) ||
        span.offset > rowSize || span.size > rowSize - span.offset) {
        recordError(self, DATABASE_INVALID, "indexBuild: field is not a declared int32 index");
        THROW("Database_indexBuild: field is not a declared int32 index");
        return DATABASE_INVALID;
    }
    memcpy(DbEntity_indexFieldMut(entity), foldedField, strlen(foldedField) + 1u);
    DbEntity_setIndexOffset(entity, span.offset);
    DbEntity_setIndexDirty(entity, 1u);
    if (!indexRebuild(self, entity)) {
        DbEntity_indexFieldMut(entity)[0] = '\0';
        recordError(self, DATABASE_EXHAUSTED, "indexBuild: index allocation failed");
        THROW("Database_indexBuild: index allocation failed");
        return DATABASE_EXHAUSTED;
    }
    recordError(self, DATABASE_OK, "");
    return DATABASE_OK;
}

/**
 * Reports whether an entity declares an index for that field. This is the
 * declaration, not the records: after a load the records are dropped and the
 * next query rebuilds them, so the answer stays true meanwhile.
 */
bool Database_indexed(Database self, string entityName, string fieldName) {
    if (!self.pointer || self.pointer == FREED || entityName == nullptr || fieldName == nullptr)
        return false;
    utf8 foldedEntity[DB_ENTITY_NAME_BYTES];
    utf8 foldedField[REFLECT_FIELD_NAME_BYTES];
    if (!VariableSlot_foldName(entityName, foldedEntity) ||
        !VariableSlot_foldName(fieldName, foldedField))
        return false;
    i32 entityIndex = findEntity(self, foldedEntity);
    if (entityIndex < 0)
        return false;
    DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) entityIndex);
    if (entity == nullptr || DbEntity_indexField(entity)[0] == '\0')
        return false;
    return string_equals(DbEntity_indexField(entity), foldedField);
}

/** NAMED FIELD RESOLUTION */

/**
 * Resolve a field NAME to its in-row byte span, for a consumer that has no C
 * struct to take the offset from. Read-only: it allocates nothing, disturbs no
 * index, and preserves prior state on every rejection.
 */
DatabaseFieldSpan Database_fieldSpan(Database self, string entityName,
                                     string fieldName) {
    DatabaseFieldSpan span = { DATABASE_INVALID, 0u, 0u };
    if (!self.pointer || self.pointer == FREED || entityName == nullptr || fieldName == nullptr) {
        THROW("Database_fieldSpan: null argument");
        return span;
    }
    i32 index = Database_entityIndex(self, entityName);
    if (index < 0) {
        span.code = DATABASE_ABSENT;
        THROW("Database_fieldSpan: no such entity");
        return span;
    }
    const DbEntity *entity = (const DbEntity*) ChunkedList_slot(Database_entities(self),
                                                               (u32) index);
    Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
    if (entity == nullptr || schema == nullptr) {
        span.code = DATABASE_ABSENT;
        THROW("Database_fieldSpan: no such entity");
        return span;
    }
    DbFieldSpan resolved = resolveField(entity, fieldName);
    if (resolved.code != DATABASE_OK) {
        span.code = resolved.code;
        THROW("Database_fieldSpan: field did not resolve");
        return span;
    }
    u32 stride = Struct_getSize(schema);
    if (resolved.size == 0u || resolved.offset > stride ||
        resolved.size > stride - resolved.offset) {
        span.code = DATABASE_INVALID;
        THROW("Database_fieldSpan: field span leaves the row");
        return span;
    }
    span.code = DATABASE_OK;
    span.offset = resolved.offset;
    span.size = resolved.size;
    return span;
}

/** DIAGNOSTICS */

/**
 * Returns the latest Database error code, using DATABASE_INVALID for nullptr.
 */
i32 Database_errorCode(Database self) {
    return (self.pointer && self.pointer != FREED) ? Database_lastCode(self) : DATABASE_INVALID;
}

/**
 * Copies the last error text into a bounded destination and returns copied
 * bytes, or -1 for invalid arguments; truncation is NUL-terminated.
 */
i32 Database_lastError(Database self, utf8 *out, bytes outCap) {
    if (!self.pointer || self.pointer == FREED || out == nullptr || outCap == 0u)
        return -1;
    string err = Database_lastErrorText(self);
    bytes len = strlen(err);
    bytes copy = len < outCap - 1u ? len : outCap - 1u;
    memcpy(out, err, copy);
    out[copy] = '\0';
    return (i32) copy;
}

/**
 * Maps a Database error code to static human-readable text, including unknown
 * values.
 */
string Database_errorText(i32 code) {
    switch (code) {
        case DATABASE_OK:        return "ok";
        case DATABASE_INVALID:   return "invalid argument";
        case DATABASE_DUPLICATE: return "duplicate entity";
        case DATABASE_ABSENT:    return "absent entity";
        case DATABASE_EXHAUSTED: return "allocation exhausted";
        case DATABASE_IO:        return "durable store IO failure";
        case DATABASE_CORRUPT:   return "durable store data rejected";
        default:                 return "unknown";
    }
}

/** PERSISTENCE (M2, .vexdb) */

;;INTENTION("NO ENDIANNESS NEEDED: values are raw u8[] in native little-endian host memory order, never text-encoded")
/**
 * NO ENDIANNESS NEEDED!! We just write the value bytes in memory order (left
 * to right) and call it a day, not laziness, but because a byte[]
 * right-to-the-point is more native than byte-swap machinery and needs no
 * complication. Every supported host is little-endian (Apple Silicon arm64
 * floor; Windows x86_64), so there is no cross-endian peer to serve. Values are
 * raw u8[] spans, nothing is encoded as text. toString() is a cold converter
 * for humans, never a storage format.
 */

#define DATABASE_STORE_ROOT_ID 1u
#define DATABASE_STORE_VERSION 2u
#define DATABASE_STORE_ROOT_MAGIC "DBROOT01"
#define DATABASE_STORE_CATALOG_MAGIC "DBCAT001"

/**
 * Writes the full byte span, retrying i16 writes; returns false on a
 * non-progressing or failed write.
 */
static bool writeAll(File file, const_any src, bytes length) {
    const u8 *p = (const u8*) src;
    bytes done = 0u;
    while (done < length) {
        i64 n = File_write(file, p + done, (i64) (length - done));
        if (n <= 0)
            return false;
        done += (bytes) n;
    }
    return true;
}

/**
 * Reads the requested byte span, retrying i16 reads; returns false on EOF or
 * a failed read before completion.
 */
static bool readAll(File file, any dest, bytes length) {
    u8 *p = (u8*) dest;
    bytes done = 0u;
    while (done < length) {
        i64 n = File_read(file, p + done, (i64) (length - done));
        if (n <= 0)
            return false;
        done += (bytes) n;
    }
    return true;
}

/**
 * Flushes the File stream and fsyncs its OS handle before publication. This is
 * implemented for the macOS/POSIX floor; Windows durability is not provided.
 */
static bool syncFile(File file) {
    if ((!file.pointer || file.pointer == FREED) || File_flush(file) != true)
        return false;
    FILE *handle = File_handle(file);
    if (handle == nullptr)
        return false;
    return fsync(fileno(handle)) == 0;
}

/** Checks payload records against registered, empty entities without mutation. */
static i32 loadPayload(Database self, const u8 *payload, bytes length,
                           u32 entityCount) {
    bytes offset = 0u;
    for (u32 e = 0u; e < entityCount; e++) {
        if (offset > length || length - offset < sizeof(VexDbEntity))
            return DATABASE_INVALID;
        VexDbEntity record;
        memcpy(&record, payload + offset, sizeof(record));
        offset += sizeof(record);
        if (record.stride == 0u)
            return DATABASE_INVALID;
        if (memchr(record.name, '\0', sizeof(record.name)) == nullptr)
            return DATABASE_INVALID;
        bytes rowBytes = (bytes) record.stride * (bytes) record.rowCount;
        if (rowBytes > length || offset > length - rowBytes)
            return DATABASE_INVALID;
        i32 index = Database_entityIndex(self, record.name);
        if (index < 0)
            return DATABASE_ABSENT;
        DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) index);
        Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
        ChunkedList rows = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
        if (entity == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED))
            return DATABASE_ABSENT;
        if (Struct_getSize(schema) != record.stride)
            return DATABASE_INVALID;
        if (ChunkedList_size(rows) != 0u)
            return DATABASE_DUPLICATE;
        for (u32 prior = 0u; prior < e; prior++) {
            bytes previousOffset = 0u;
            VexDbEntity previous = {0};
            for (u32 p = 0u; p <= prior; p++) {
                memcpy(&previous, payload + previousOffset, sizeof(previous));
                if (p == prior)
                    break;
                previousOffset += sizeof(previous) +
                    (bytes) previous.stride * (bytes) previous.rowCount;
            }
            if (memchr(previous.name, '\0', sizeof(previous.name)) == nullptr)
                return DATABASE_INVALID;
            if (Database_entityIndex(self, previous.name) == index)
                return DATABASE_DUPLICATE;
        }
        offset += rowBytes;
    }
    return offset == length ? DATABASE_OK : DATABASE_INVALID;
}

/** Frees every owned row in a temporary list and then releases the list. */
static fn freeOwnedRows(ChunkedList rows) {
    if ((!rows.pointer || rows.pointer == FREED))
        return;
    u32 count = ChunkedList_size(rows);
    for (u32 i = 0u; i < count; i++) {
        u8 *slot = ChunkedList_slot(rows, i);
        if (slot != nullptr)
            (discard) MemoryArena_free(Darkbase_arena(), *(any*) slot);
    }
    (discard) ChunkedList_free(rows);
}

/**
 * Builds every entity's rows off to the side, then swaps all lists only after
 * every allocation succeeds. Rejection leaves every target entity untouched.
 */
static i32 loadCommit(Database self, const u8 *payload, bytes length,
                          u32 entityCount) {
    if (entityCount == 0u)
        return length == 0u ? DATABASE_OK : DATABASE_INVALID;
    if ((bytes) entityCount > SIZE_MAX / sizeof(DbLoadStage))
        return DATABASE_EXHAUSTED;
    bytes stageBytes = (bytes) entityCount * sizeof(DbLoadStage);
    DbLoadStage *stages = (DbLoadStage*) MemoryArena_alloc(Darkbase_arena(), 0u, stageBytes);
    if (stages == nullptr)
        return DATABASE_EXHAUSTED;
    memset(stages, 0, stageBytes);

    i32 status = DATABASE_OK;
    u32 staged = 0u;
    bytes offset = 0u;
    for (u32 e = 0u; e < entityCount && status == DATABASE_OK; e++) {
        VexDbEntity record;
        memcpy(&record, payload + offset, sizeof(record));
        offset += sizeof(record);
        i32 index = Database_entityIndex(self, record.name);
        DbEntity *entity = index < 0 ? nullptr : (DbEntity*) ChunkedList_slot(
            Database_entities(self), (u32) index);
        if (entity == nullptr) {
            status = DATABASE_ABSENT;
            break;
        }
        for (u32 p = 0u; p < staged; p++)
            if (stages[p].entity == entity)
                status = DATABASE_DUPLICATE;
        if (status != DATABASE_OK)
            break;

        ChunkedList rows = ChunkedList_3(ID_DB_DATABASE_ROW,
            (u32) sizeof(any), Database_chunkBytes(self));
        if ((!rows.pointer || rows.pointer == FREED)) {
            status = DATABASE_EXHAUSTED;
            break;
        }
        stages[staged].entity = entity;
        stages[staged].rows = rows;
        staged++;
        if (!ChunkedList_reserve(rows, record.rowCount)) {
            status = DATABASE_EXHAUSTED;
            break;
        }
        for (u32 r = 0u; r < record.rowCount; r++) {
            any copy = MemoryArena_alloc(Darkbase_arena(), TYPE_DB_DATABASE_ROW_SINGLETON, record.stride);
            if (copy == nullptr) {
                status = DATABASE_EXHAUSTED;
                break;
            }
            memcpy(copy, payload + offset + (bytes) r * record.stride, record.stride);
            u8 *slot = ChunkedList_addSlot(rows);
            if (slot == nullptr) {
                (discard) MemoryArena_free(Darkbase_arena(), copy);
                status = DATABASE_EXHAUSTED;
                break;
            }
            *((any*) slot) = copy;
        }
        offset += (bytes) record.stride * (bytes) record.rowCount;
    }
    if (status == DATABASE_OK && offset != length)
        status = DATABASE_INVALID;

    if (status == DATABASE_OK) {
        for (u32 i = 0u; i < staged; i++) {
            DbEntity *entity = stages[i].entity;
            ChunkedList oldRows = DbEntity_rows(entity);
            DbEntity_setRows(entity, stages[i].rows);
            DbEntity_setOwned(entity, 1u);
            stages[i].rows = ChunkedList_zero();
            if (oldRows.pointer && oldRows.pointer != FREED)
                (discard) ChunkedList_free(oldRows);
            if (stages[i].indexRecords.pointer && stages[i].indexRecords.pointer != FREED) {
                indexDrop(entity);
                memcpy(DbEntity_indexFieldMut(entity), stages[i].indexField,
                       sizeof(((DbEntity) {0}).indexField));
                DbEntity_setIndexOffset(entity, stages[i].indexOffset);
                DbEntity_setIndexDirty(entity, 0u);
                DbEntity_setIndexRecords(entity, stages[i].indexRecords);
                stages[i].indexRecords = ChunkedList_zero();
            } else {
                indexInvalidate(entity);
            }
        }
    }
    for (u32 i = 0u; i < staged; i++) {
        freeOwnedRows(stages[i].rows);
        if (stages[i].indexRecords.pointer && stages[i].indexRecords.pointer != FREED)
            (discard) ChunkedList_free(stages[i].indexRecords);
    }
    (discard) MemoryArena_free(Darkbase_arena(), stages);
    return status;
}

/**
 * Writes a CRC-protected native-endian snapshot to a temporary sibling, syncs
 * it, then renames it over the destination; failures preserve the old file.
 */
i32 Database_save(Database self, string path) {
    if (!self.pointer || self.pointer == FREED || path == nullptr) {
        recordError(self, DATABASE_INVALID, "save: null database or path");
        THROW("Database_save: null database or path");
        return DATABASE_INVALID;
    }
    u32 entities = Database_entityCount(self);
    ChunkedList entityList = Database_entities(self);
    u64 rowTotal = 0u;
    for (u32 i = 0u; i < entities; i++) {
        DbEntity *entity = (DbEntity*) ChunkedList_slot(entityList, i);
        Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
        if (entity == nullptr || schema == nullptr || Struct_getSize(schema) == 0u) {
            recordError(self, DATABASE_INVALID, "save: entity has no row stride");
            THROW("Database_save: entity has no row stride");
            return DATABASE_INVALID;
        }
        ChunkedList rows = DbEntity_rows(entity);
        rowTotal += (rows.pointer && rows.pointer != FREED) ? ChunkedList_size(rows) : 0u;
    }
    utf8 tmp[FILE_PATH_MAX + 32];
    i32 tmpLen = snprintf(tmp, sizeof(tmp), "%s.%lld.tmp", path, (i64) getpid());
    if (tmpLen < 0 || (bytes) tmpLen >= sizeof(tmp)) {
        recordError(self, DATABASE_INVALID, "save: path too long");
        THROW("Database_save: path too long");
        return DATABASE_INVALID;
    }
    File file = File_open(tmp, FILE_MODE_WRITE | FILE_MODE_CREATE | FILE_MODE_TRUNCATE);
    if ((!file.pointer || file.pointer == FREED)) {
        recordError(self, DATABASE_INVALID, "save: cannot open temp file");
        THROW("Database_save: cannot open temp file");
        return DATABASE_INVALID;
    }
    VexDbHeader header;
    memset(&header, 0, sizeof(header));
    memcpy(header.magic, VEX_DB_MAGIC, 7u);
    header.version = VEX_DB_VERSION;
    header.entityCount = entities;
    header.rowCount = rowTotal;
    u32 crc = CRC32_SEED;
    bool ok = writeAll(file, &header, sizeof(header));
    for (u32 i = 0u; ok && i < entities; i++) {
        DbEntity *entity = (DbEntity*) ChunkedList_slot(entityList, i);
        u32 stride = Struct_getSize(DbEntity_schema(entity));
        ChunkedList rows = DbEntity_rows(entity);
        u32 count = (rows.pointer && rows.pointer != FREED) ? ChunkedList_size(rows) : 0u;
        VexDbEntity record;
        memset(&record, 0, sizeof(record));
        memcpy(record.name, DbEntity_name(entity), DB_ENTITY_NAME_BYTES);
        record.stride = stride;
        record.rowCount = count;
        ok = writeAll(file, &record, sizeof(record));
        crc = Crc32_update(crc, &record, sizeof(record));
        for (u32 r = 0u; ok && r < count; r++) {
            u8 *slot = ChunkedList_slot(rows, r);
            any row = slot ? *(any*) slot : nullptr;
            if (row == nullptr) {
                ok = false;
                break;
            }
            ok = writeAll(file, row, stride);
            crc = Crc32_update(crc, row, stride);
        }
    }
    u32 trailer = Crc32_finalize(crc);
    if (ok)
        ok = writeAll(file, &trailer, VEX_DB_TRAILER_BYTES);
    if (ok)
        ok = syncFile(file);
    (discard) File_close(file);
    if (!ok) {
        remove(tmp);
        recordError(self, DATABASE_EXHAUSTED, "save: write failed");
        THROW("Database_save: write failed");
        return DATABASE_EXHAUSTED;
    }
    if (rename(tmp, path) != 0) {
        remove(tmp);
        recordError(self, DATABASE_EXHAUSTED, "save: publish failed");
        THROW("Database_save: publish rename failed");
        return DATABASE_EXHAUSTED;
    }
    recordError(self, DATABASE_OK, "");
    return DATABASE_OK;
}

/**
 * Validates a snapshot header, payload checksum, registered schemas, and empty
 * target entities before loading rows as Database-owned arena allocations.
 */
i32 Database_load(Database self, string path) {
    if (!self.pointer || self.pointer == FREED || path == nullptr) {
        recordError(self, DATABASE_INVALID, "load: null database or path");
        THROW("Database_load: null database or path");
        return DATABASE_INVALID;
    }
    File file = File_open(path, FILE_MODE_READ);
    if ((!file.pointer || file.pointer == FREED)) {
        recordError(self, DATABASE_INVALID, "load: cannot open file");
        THROW("Database_load: cannot open file");
        return DATABASE_INVALID;
    }
    VexDbHeader header;
    if (!readAll(file, &header, sizeof(header)) ||
        memcmp(header.magic, VEX_DB_MAGIC, 7u) != 0 ||
        header.version != VEX_DB_VERSION) {
        (discard) File_close(file);
        recordError(self, DATABASE_INVALID, "load: bad header");
        THROW("Database_load: bad header");
        return DATABASE_INVALID;
    }
    i64 size = File_size(file);
    i64 payloadLen = size - (i64) VEX_DB_HEADER_BYTES - (i64) VEX_DB_TRAILER_BYTES;
    if (size < (i64) (VEX_DB_HEADER_BYTES + VEX_DB_TRAILER_BYTES) || payloadLen < 0) {
        (discard) File_close(file);
        recordError(self, DATABASE_INVALID, "load: truncated file");
        THROW("Database_load: truncated file");
        return DATABASE_INVALID;
    }
    u8 *payload = nullptr;
    if (payloadLen > 0) {
        payload = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, (bytes) payloadLen);
        if (payload == nullptr) {
            (discard) File_close(file);
            recordError(self, DATABASE_EXHAUSTED, "load: payload allocation failed");
            THROW("Database_load: payload allocation failed");
            return DATABASE_EXHAUSTED;
        }
        if (!readAll(file, payload, (bytes) payloadLen)) {
            (discard) MemoryArena_free(Darkbase_arena(), payload);
            (discard) File_close(file);
            recordError(self, DATABASE_INVALID, "load: payload read failed");
            THROW("Database_load: payload read failed");
            return DATABASE_INVALID;
        }
    }
    u32 trailer = 0u;
    bool haveTrailer = readAll(file, &trailer, VEX_DB_TRAILER_BYTES);
    (discard) File_close(file);
    if (!haveTrailer) {
        if (payload)
            (discard) MemoryArena_free(Darkbase_arena(), payload);
        recordError(self, DATABASE_INVALID, "load: missing checksum");
        THROW("Database_load: missing checksum");
        return DATABASE_INVALID;
    }
    u32 crc = Crc32_finalize(Crc32_update(CRC32_SEED, payload, (bytes) payloadLen));
    if (crc != trailer) {
        if (payload)
            (discard) MemoryArena_free(Darkbase_arena(), payload);
        recordError(self, DATABASE_INVALID, "load: checksum mismatch");
        THROW("Database_load: checksum mismatch");
        return DATABASE_INVALID;
    }
    i32 status = loadPayload(self, payload, (bytes) payloadLen, header.entityCount);
    if (status == DATABASE_OK)
        status = loadCommit(self, payload, (bytes) payloadLen, header.entityCount);
    if (payload)
        (discard) MemoryArena_free(Darkbase_arena(), payload);
    if (status != DATABASE_OK) {
        recordError(self, status, "load: payload rejected");
        THROW("Database_load: payload rejected");
        return status;
    }
    recordError(self, DATABASE_OK, "");
    return DATABASE_OK;
}

/** Serializes an explicit reflected catalog followed by entity row spans. */
static u8 *databaseStoreCatalogBytes(Database self, bytes *outLength) {
    if (outLength != nullptr)
        *outLength = 0u;
    u32 entityCount = Database_entityCount(self);
    ChunkedList entityList = Database_entities(self);
    bytes length = sizeof(DatabaseStoreCatalog);
    for (u32 e = 0u; e < entityCount; e++) {
        DbEntity *entity = (DbEntity*) ChunkedList_slot(entityList, e);
        Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
        ChunkedList rows = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
        if (entity == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED))
            return nullptr;
        u32 stride = Struct_getSize(schema);
        u32 count = ChunkedList_size(rows);
        if (stride == 0u || (bytes) count > (SIZE_MAX - sizeof(DatabaseStoreEntity)) / stride)
            return nullptr;
        bytes rowBytes = (bytes) count * stride;
        bool hasIndex = DbEntity_indexField(entity)[0] != '\0';
        if (hasIndex) {
            if (((!DbEntity_indexRecords(entity).pointer || DbEntity_indexRecords(entity).pointer == FREED) || DbEntity_indexDirty(entity) != 0u) &&
                !indexRebuild(self, entity))
                return nullptr;
            if (ChunkedList_size(DbEntity_indexRecords(entity)) != count)
                return nullptr;
        }
        bytes indexBytes = !hasIndex ? 0u
            : (bytes) count * sizeof(DatabaseStoreIndexRecord);
        if (rowBytes > SIZE_MAX - indexBytes - sizeof(DatabaseStoreEntity))
            return nullptr;
        bytes region = sizeof(DatabaseStoreEntity) + rowBytes + indexBytes;
        if (length > SIZE_MAX - region)
            return nullptr;
        length += region;
    }
    u8 *raw = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, length);
    if (raw == nullptr)
        return nullptr;
    DatabaseStoreCatalog catalog;
    memset(&catalog, 0, sizeof(catalog));
    memcpy(catalog.magic, DATABASE_STORE_CATALOG_MAGIC, sizeof(catalog.magic));
    catalog.version = DATABASE_STORE_VERSION;
    catalog.entityCount = entityCount;
    memcpy(raw, &catalog, sizeof(catalog));
    bytes offset = sizeof(catalog);
    for (u32 e = 0u; e < entityCount; e++) {
        DbEntity *entity = (DbEntity*) ChunkedList_slot(entityList, e);
        u32 stride = Struct_getSize(DbEntity_schema(entity));
        ChunkedList rows = DbEntity_rows(entity);
        u32 count = ChunkedList_size(rows);
        u32 indexCount = 0u;
        if (DbEntity_indexField(entity)[0] != '\0') {
            if (((!DbEntity_indexRecords(entity).pointer || DbEntity_indexRecords(entity).pointer == FREED) || DbEntity_indexDirty(entity) != 0u) &&
                !indexRebuild(self, entity)) {
                (discard) MemoryArena_free(Darkbase_arena(), raw);
                return nullptr;
            }
            indexCount = ChunkedList_size(DbEntity_indexRecords(entity));
            if (indexCount != count) {
                (discard) MemoryArena_free(Darkbase_arena(), raw);
                return nullptr;
            }
        }
        DatabaseStoreEntity record;
        memset(&record, 0, sizeof(record));
        memcpy(record.name, DbEntity_name(entity), sizeof(record.name));
        record.stride = stride;
        record.rowCount = count;
        memcpy(record.indexField, DbEntity_indexField(entity), sizeof(record.indexField));
        record.indexOffset = indexCount == 0u ? 0u : DbEntity_indexOffset(entity);
        record.indexCount = indexCount;
        memcpy(raw + offset, &record, sizeof(record));
        offset += sizeof(record);
        for (u32 r = 0u; r < count; r++) {
            u8 *slot = ChunkedList_slot(rows, r);
            any row = slot == nullptr ? nullptr : *((any*) slot);
            if (row == nullptr) {
                (discard) MemoryArena_free(Darkbase_arena(), raw);
                return nullptr;
            }
            memcpy(raw + offset, row, stride);
            offset += stride;
        }
        ChunkedList indexRecords = DbEntity_indexRecords(entity);
        for (u32 r = 0u; r < indexCount; r++) {
            DbIndexRecord *source = indexAt(indexRecords, r);
            DatabaseStoreIndexRecord entry;
            entry.key = DbIndexRecord_key(source);
            entry.rowIndex = DbIndexRecord_rowIndex(source);
            memcpy(raw + offset, &entry, sizeof(entry));
            offset += sizeof(entry);
        }
    }
    if (outLength != nullptr)
        *outLength = offset;
    return raw;
}

;;GETTER
static inline string DatabaseStoreRoot_magic(const DatabaseStoreRoot *r)
{
    return (*r).magic;
}
;;GETTER
static inline u32 DatabaseStoreRoot_version(const DatabaseStoreRoot *r)
{
    return (*r).version;
}
;;GETTER
static inline u32 DatabaseStoreRoot_reserved(const DatabaseStoreRoot *r)
{
    return (*r).reserved;
}

/** Reads and validates the fixed catalog publication point. */
static bool databaseStoreReadRoot(Store store, u8 *pageBytes,
                                  DatabaseStoreRoot *outRoot) {
    u32 length = 0u;
    u32 kind = 0u;
    bool truncated = false;
    StoreCode code = Store_page_read(store, DATABASE_STORE_ROOT_ID, pageBytes,
        Store_pageSize(store), &length, &kind, &truncated);
    if (code != STORE_OK || truncated || kind != PAGE_KIND_CATALOG ||
        length != sizeof(*outRoot))
        return false;
    memcpy(outRoot, pageBytes, sizeof(*outRoot));
    return memcmp(DatabaseStoreRoot_magic(outRoot), DATABASE_STORE_ROOT_MAGIC, 8u) == 0 &&
        DatabaseStoreRoot_version(outRoot) == DATABASE_STORE_VERSION &&
        DatabaseStoreRoot_reserved(outRoot) == 0u;
}

/** Ensures a fresh Store has the fixed, empty root page at logical page id one. */
static bool databaseStoreEnsureRoot(Store store) {
    if (Store_pageCount(store) != 0u) {
        u32 pageSize = Store_pageSize(store);
        u8 *pageBytes = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, pageSize);
        if (pageBytes == nullptr)
            return false;
        DatabaseStoreRoot existing;
        bool valid = databaseStoreReadRoot(store, pageBytes, &existing);
        (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
        return valid;
    }
    DatabaseStoreRoot root;
    memset(&root, 0, sizeof(root));
    memcpy(root.magic, DATABASE_STORE_ROOT_MAGIC, 8u);
    root.version = DATABASE_STORE_VERSION;
    u32 pageId = 0u;
    return Store_add(store, PAGE_KIND_CATALOG, (const u8*) &root,
                     (u32) sizeof(root), &pageId) == STORE_OK &&
        pageId == DATABASE_STORE_ROOT_ID;
}

/** Validates a Store catalog and atomically publishes owned row lists. */
static i32 databaseStoreLoadCommit(Database self, const u8 *data,
                                       bytes length) {
    if (length < sizeof(DatabaseStoreCatalog))
        return DATABASE_CORRUPT;
    DatabaseStoreCatalog catalog;
    memcpy(&catalog, data, sizeof(catalog));
    if (memcmp(catalog.magic, DATABASE_STORE_CATALOG_MAGIC, sizeof(catalog.magic)) != 0 ||
        catalog.version != DATABASE_STORE_VERSION ||
        (bytes) catalog.entityCount > (length - sizeof(catalog)) /
            sizeof(DatabaseStoreEntity))
        return DATABASE_CORRUPT;

    bytes offset = sizeof(catalog);
    for (u32 e = 0u; e < catalog.entityCount; e++) {
        if (offset > length || length - offset < sizeof(DatabaseStoreEntity))
            return DATABASE_CORRUPT;
        DatabaseStoreEntity record;
        memcpy(&record, data + offset, sizeof(record));
        offset += sizeof(record);
        if (record.stride == 0u || memchr(record.name, '\0', sizeof(record.name)) == nullptr ||
            (bytes) record.rowCount > SIZE_MAX / record.stride)
            return DATABASE_CORRUPT;
        bytes rowBytes = (bytes) record.rowCount * record.stride;
        if (rowBytes > length - offset)
            return DATABASE_CORRUPT;
        i32 index = Database_entityIndex(self, record.name);
        if (index < 0)
            return DATABASE_ABSENT;
        DbEntity *entity = (DbEntity*) ChunkedList_slot(Database_entities(self), (u32) index);
        Struct *schema = entity == nullptr ? nullptr : DbEntity_schema(entity);
        ChunkedList rows = entity == nullptr ? ChunkedList_zero() : DbEntity_rows(entity);
        if (entity == nullptr || schema == nullptr || (!rows.pointer || rows.pointer == FREED))
            return DATABASE_ABSENT;
        if (Struct_getSize(schema) != record.stride)
            return DATABASE_INVALID;
        if (record.indexCount != 0u) {
            if (record.indexField[0] == '\0' || record.indexCount != record.rowCount)
                return DATABASE_CORRUPT;
            if (record.indexOffset > record.stride ||
                sizeof(i32) > record.stride - record.indexOffset)
                return DATABASE_CORRUPT;
            DbFieldSpan span = resolveField(entity, record.indexField);
            if (span.code != DATABASE_OK || span.offset != record.indexOffset ||
                span.size != sizeof(i32) || !Field_isIndexed(span.field))
                return DATABASE_CORRUPT;
        }
        bytes indexBytes = (bytes) record.indexCount *
            sizeof(DatabaseStoreIndexRecord);
        if (indexBytes > length - offset - rowBytes)
            return DATABASE_CORRUPT;
        if (record.indexCount != 0u) {
            const u8 *rows = data + offset;
            const u8 *entries = rows + rowBytes;
            i32 lastKey = 0;
            for (u32 r = 0u; r < record.indexCount; r++) {
                DatabaseStoreIndexRecord entry;
                memcpy(&entry, entries + (bytes) r * sizeof(entry), sizeof(entry));
                if (entry.rowIndex >= record.rowCount)
                    return DATABASE_CORRUPT;
                i32 key = 0;
                memcpy(&key, rows + (bytes) entry.rowIndex * record.stride +
                    record.indexOffset, sizeof(key));
                if (key != entry.key || (r != 0u && entry.key < lastKey))
                    return DATABASE_CORRUPT;
                lastKey = entry.key;
            }
        }
        if (ChunkedList_size(DbEntity_rows(entity)) != 0u)
            return DATABASE_DUPLICATE;
        bytes priorOffset = sizeof(catalog);
        for (u32 prior = 0u; prior < e; prior++) {
            DatabaseStoreEntity previous;
            memcpy(&previous, data + priorOffset, sizeof(previous));
            if (string_equals(previous.name, record.name))
                return DATABASE_DUPLICATE;
            priorOffset += sizeof(previous) +
                (bytes) previous.rowCount * previous.stride +
                (bytes) previous.indexCount * sizeof(DatabaseStoreIndexRecord);
        }
        offset += rowBytes + indexBytes;
    }
    if (offset != length)
        return DATABASE_CORRUPT;
    if (catalog.entityCount == 0u)
        return DATABASE_OK;
    if ((bytes) catalog.entityCount > SIZE_MAX / sizeof(DbLoadStage))
        return DATABASE_EXHAUSTED;
    bytes stageBytes = (bytes) catalog.entityCount * sizeof(DbLoadStage);
    DbLoadStage *stages = (DbLoadStage*) MemoryArena_alloc(Darkbase_arena(), 0u, stageBytes);
    if (stages == nullptr)
        return DATABASE_EXHAUSTED;
    memset(stages, 0, stageBytes);
    offset = sizeof(catalog);
    i32 status = DATABASE_OK;
    u32 staged = 0u;
    for (u32 e = 0u; e < catalog.entityCount && status == DATABASE_OK; e++) {
        DatabaseStoreEntity record;
        memcpy(&record, data + offset, sizeof(record));
        offset += sizeof(record);
        i32 index = Database_entityIndex(self, record.name);
        DbEntity *entity = index < 0 ? nullptr : (DbEntity*) ChunkedList_slot(
            Database_entities(self), (u32) index);
        if (entity == nullptr) {
            status = DATABASE_ABSENT;
            break;
        }
        ChunkedList rows = ChunkedList_3(ID_DB_DATABASE_ROW,
            (u32) sizeof(any), Database_chunkBytes(self));
        if ((!rows.pointer || rows.pointer == FREED)) {
            status = DATABASE_EXHAUSTED;
            break;
        }
        stages[staged].entity = entity;
        stages[staged].rows = rows;
        staged++;
        if (!ChunkedList_reserve(rows, record.rowCount)) {
            status = DATABASE_EXHAUSTED;
            break;
        }
        for (u32 r = 0u; r < record.rowCount; r++) {
            any copy = MemoryArena_alloc(Darkbase_arena(), TYPE_DB_DATABASE_ROW_SINGLETON, record.stride);
            if (copy == nullptr) {
                status = DATABASE_EXHAUSTED;
                break;
            }
            memcpy(copy, data + offset + (bytes) r * record.stride, record.stride);
            u8 *slot = ChunkedList_addSlot(rows);
            if (slot == nullptr) {
                (discard) MemoryArena_free(Darkbase_arena(), copy);
                status = DATABASE_EXHAUSTED;
                break;
            }
            *((any*) slot) = copy;
        }
        if (status == DATABASE_OK && record.indexCount != 0u) {
            ChunkedList records = ChunkedList_3(ID_DB_DATABASE_ROW,
                (u32) sizeof(DbIndexRecord), Database_chunkBytes(self));
            if ((!records.pointer || records.pointer == FREED) || !ChunkedList_reserve(records, record.indexCount)) {
                (discard) ChunkedList_free(records);
                status = DATABASE_EXHAUSTED;
                break;
            }
            for (u32 r = 0u; r < record.indexCount; r++) {
                DatabaseStoreIndexRecord entry;
                memcpy(&entry, data + offset +
                    (bytes) record.rowCount * record.stride +
                    (bytes) r * sizeof(entry), sizeof(entry));
                u8 *rowSlot = ChunkedList_slot(rows, entry.rowIndex);
                u8 *slot = rowSlot == nullptr ? nullptr : ChunkedList_addSlot(records);
                if (slot == nullptr) {
                    (discard) ChunkedList_free(records);
                    status = DATABASE_EXHAUSTED;
                    break;
                }
                DbIndexRecord *target = (DbIndexRecord*) slot;
                DbIndexRecord_setKey(target, entry.key);
                DbIndexRecord_setRowIndex(target, entry.rowIndex);
                DbIndexRecord_setRow(target, *((any*) rowSlot));
            }
            if (status != DATABASE_OK)
                break;
            stages[staged - 1u].indexRecords = records;
            memcpy(stages[staged - 1u].indexField, record.indexField,
                   sizeof(record.indexField));
            stages[staged - 1u].indexOffset = record.indexOffset;
        }
        offset += (bytes) record.rowCount * record.stride +
            (bytes) record.indexCount * sizeof(DatabaseStoreIndexRecord);
    }
    if (status == DATABASE_OK) {
        for (u32 i = 0u; i < staged; i++) {
            DbEntity *entity = stages[i].entity;
            ChunkedList oldRows = DbEntity_rows(entity);
            DbEntity_setRows(entity, stages[i].rows);
            DbEntity_setOwned(entity, 1u);
            stages[i].rows = ChunkedList_zero();
            if (oldRows.pointer && oldRows.pointer != FREED)
                (discard) ChunkedList_free(oldRows);
            if (stages[i].indexRecords.pointer && stages[i].indexRecords.pointer != FREED) {
                indexDrop(entity);
                memcpy(DbEntity_indexFieldMut(entity), stages[i].indexField,
                       sizeof(((DbEntity) {0}).indexField));
                DbEntity_setIndexOffset(entity, stages[i].indexOffset);
                DbEntity_setIndexDirty(entity, 0u);
                DbEntity_setIndexRecords(entity, stages[i].indexRecords);
                stages[i].indexRecords = ChunkedList_zero();
            } else {
                indexInvalidate(entity);
            }
        }
    }
    for (u32 i = 0u; i < staged; i++) {
        freeOwnedRows(stages[i].rows);
        if (stages[i].indexRecords.pointer && stages[i].indexRecords.pointer != FREED)
            (discard) ChunkedList_free(stages[i].indexRecords);
    }
    (discard) MemoryArena_free(Darkbase_arena(), stages);
    return status;
}

/** Publishes page-chain bytes, then atomically replaces the root page. */
i32 Database_saveStore(Database self, Store store) {
    if (!self.pointer || self.pointer == FREED || (!store.pointer || store.pointer == FREED) || !Store_isOpen(store)) {
        recordError(self, DATABASE_INVALID, "saveStore: invalid database or closed store");
        THROW("Database_saveStore: invalid database or closed store");
        return DATABASE_INVALID;
    }
    if (!databaseStoreEnsureRoot(store)) {
        recordError(self, DATABASE_IO, "saveStore: root page admission failed");
        THROW("Database_saveStore: root page admission failed");
        return DATABASE_IO;
    }
    bytes length = 0u;
    u8 *raw = databaseStoreCatalogBytes(self, &length);
    if (raw == nullptr) {
        recordError(self, DATABASE_EXHAUSTED, "saveStore: catalog serialization failed");
        THROW("Database_saveStore: catalog serialization failed");
        return DATABASE_EXHAUSTED;
    }
    u32 pageSize = Store_pageSize(store);
    bytes chunkCapacity = (bytes) pageSize - PAGE_HEADER_BYTES - sizeof(DatabaseStoreLink);
    u32 nextPage = 0u;
    bytes end = length;
    bool ok = chunkCapacity > 0u;
    while (ok && end > 0u) {
        bytes start = end > chunkCapacity ? end - chunkCapacity : 0u;
        u32 chunkBytes = (u32) (end - start);
        bytes payloadLength = sizeof(DatabaseStoreLink) + chunkBytes;
        u8 *payload = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, payloadLength);
        if (payload == nullptr) {
            ok = false;
            break;
        }
        DatabaseStoreLink link = { nextPage, chunkBytes, start };
        memcpy(payload, &link, sizeof(link));
        memcpy(payload + sizeof(link), raw + start, chunkBytes);
        u32 pageId = 0u;
        StoreCode added = Store_add(store, PAGE_KIND_LEAF, payload,
                                    (u32) payloadLength, &pageId);
        (discard) MemoryArena_free(Darkbase_arena(), payload);
        if (added != STORE_OK) {
            ok = false;
            break;
        }
        nextPage = pageId;
        end = start;
    }
    if (!ok) {
        (discard) MemoryArena_free(Darkbase_arena(), raw);
        recordError(self, DATABASE_IO, "saveStore: data-page write failed before publication");
        THROW("Database_saveStore: data-page write failed before publication");
        return DATABASE_IO;
    }
    DatabaseStoreRoot root;
    memset(&root, 0, sizeof(root));
    memcpy(root.magic, DATABASE_STORE_ROOT_MAGIC, 8u);
    root.version = DATABASE_STORE_VERSION;
    root.firstPage = nextPage;
    root.length = length;
    root.crc = Crc32_finalize(Crc32_update(CRC32_SEED, raw, length));
    bool published = Store_page_write(store, DATABASE_STORE_ROOT_ID, PAGE_KIND_CATALOG,
        (const u8*) &root, (u32) sizeof(root)) == STORE_OK;
    (discard) MemoryArena_free(Darkbase_arena(), raw);
    if (!published) {
        recordError(self, DATABASE_IO, "saveStore: root publication failed; reopen to resolve");
        THROW("Database_saveStore: root publication failed; reopen to resolve");
        return DATABASE_IO;
    }
    recordError(self, DATABASE_OK, "");
    return DATABASE_OK;
}

/** Loads the root-selected page chain, validates bytes, then stages rows atomically. */
i32 Database_loadStore(Database self, Store store) {
    if (!self.pointer || self.pointer == FREED || (!store.pointer || store.pointer == FREED) || !Store_isOpen(store)) {
        recordError(self, DATABASE_INVALID, "loadStore: invalid database or closed store");
        THROW("Database_loadStore: invalid database or closed store");
        return DATABASE_INVALID;
    }
    u32 pageSize = Store_pageSize(store);
    u8 *pageBytes = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, pageSize);
    if (pageBytes == nullptr) {
        recordError(self, DATABASE_EXHAUSTED, "loadStore: page buffer allocation failed");
        THROW("Database_loadStore: page buffer allocation failed");
        return DATABASE_EXHAUSTED;
    }
    DatabaseStoreRoot root;
    bool rootOk = databaseStoreReadRoot(store, pageBytes, &root);
    u32 pageCount = Store_pageCount(store);
    bytes chunkCapacity = (bytes) pageSize - PAGE_HEADER_BYTES - sizeof(DatabaseStoreLink);
    bytes maxCatalogBytes = pageCount > 1u ?
        (bytes) (pageCount - 1u) * chunkCapacity : 0u;
    if (!rootOk || root.length == 0u || (u64) (bytes) root.length != root.length ||
        root.length > maxCatalogBytes) {
        (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
        recordError(self, DATABASE_CORRUPT, "loadStore: root page is absent or invalid");
        THROW("Database_loadStore: root page is absent or invalid");
        return DATABASE_CORRUPT;
    }
    bytes length = (bytes) root.length;
    u8 *raw = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, length);
    if (raw == nullptr) {
        (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
        recordError(self, DATABASE_EXHAUSTED, "loadStore: snapshot buffer allocation failed");
        THROW("Database_loadStore: snapshot buffer allocation failed");
        return DATABASE_EXHAUSTED;
    }
    bytes offset = 0u;
    u32 pageId = root.firstPage;
    u32 visited = 0u;
    bool valid = pageId != 0u;
    while (valid && offset < length) {
        if (pageId == 0u || pageId > Store_pageCount(store) ||
            visited++ >= Store_pageCount(store)) {
            valid = false;
            break;
        }
        u32 used = 0u;
        u32 kind = 0u;
        bool truncated = false;
        StoreCode readCode = Store_page_read(store, pageId, pageBytes, pageSize,
            &used, &kind, &truncated);
        if (readCode != STORE_OK || truncated || kind != PAGE_KIND_LEAF ||
            used < sizeof(DatabaseStoreLink)) {
            valid = false;
            break;
        }
        DatabaseStoreLink link;
        memcpy(&link, pageBytes, sizeof(link));
        if (link.offset != offset || link.chunkBytes != used - sizeof(link) ||
            link.chunkBytes == 0u || link.chunkBytes > length - offset) {
            valid = false;
            break;
        }
        memcpy(raw + offset, pageBytes + sizeof(link), link.chunkBytes);
        offset += link.chunkBytes;
        pageId = link.nextPage;
    }
    valid = valid && offset == length && pageId == 0u &&
        Crc32_finalize(Crc32_update(CRC32_SEED, raw, length)) == root.crc;
    (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
    if (!valid) {
        (discard) MemoryArena_free(Darkbase_arena(), raw);
        recordError(self, DATABASE_CORRUPT, "loadStore: page chain or snapshot checksum rejected");
        THROW("Database_loadStore: page chain or snapshot checksum rejected");
        return DATABASE_CORRUPT;
    }
    i32 status = databaseStoreLoadCommit(self, raw, length);
    (discard) MemoryArena_free(Darkbase_arena(), raw);
    if (status != DATABASE_OK) {
        recordError(self, status, "loadStore: registered schemas rejected snapshot");
        THROW("Database_loadStore: registered schemas rejected snapshot");
        return status;
    }
    recordError(self, DATABASE_OK, "");
    return DATABASE_OK;
}

/** Reads one validated persisted entity descriptor as an owned value record. */
DatabaseCatalogEntry Database_storeCatalogEntry(Store store, u32 wantedIndex) {
    DatabaseCatalogEntry result;
    memset(&result, 0, sizeof(result));
    result.code = DATABASE_INVALID;
    if ((!store.pointer || store.pointer == FREED) || !Store_isOpen(store)) {
        THROW("Database_storeCatalogEntry: invalid or closed store");
        return result;
    }
    u32 pageSize = Store_pageSize(store);
    u32 pageCount = Store_pageCount(store);
    bytes chunkCapacity = (bytes) pageSize - PAGE_HEADER_BYTES -
        sizeof(DatabaseStoreLink);
    bytes maxBytes = pageCount > 1u ? (bytes) (pageCount - 1u) * chunkCapacity : 0u;
    u8 *pageBytes = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, pageSize);
    if (pageBytes == nullptr) {
        result.code = DATABASE_EXHAUSTED;
        THROW("Database_storeCatalogEntry: page buffer allocation failed");
        return result;
    }
    DatabaseStoreRoot root;
    bool rootValid = databaseStoreReadRoot(store, pageBytes, &root);
    if (!rootValid || root.length == 0u ||
        (u64) (bytes) root.length != root.length || root.length > maxBytes) {
        (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
        result.code = DATABASE_CORRUPT;
        THROW("Database_storeCatalogEntry: root page is absent or invalid");
        return result;
    }
    bytes length = (bytes) root.length;
    u8 *raw = (u8*) MemoryArena_alloc(Darkbase_arena(), 0u, length);
    if (raw == nullptr) {
        (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
        result.code = DATABASE_EXHAUSTED;
        THROW("Database_storeCatalogEntry: catalog allocation failed");
        return result;
    }
    bytes offset = 0u;
    u32 pageId = root.firstPage;
    u32 visited = 0u;
    bool valid = pageId != 0u;
    while (valid && offset < length) {
        if (pageId == 0u || pageId > pageCount || visited++ >= pageCount) {
            valid = false;
            break;
        }
        u32 used = 0u;
        u32 kind = 0u;
        bool truncated = false;
        StoreCode code = Store_page_read(store, pageId, pageBytes, pageSize,
            &used, &kind, &truncated);
        if (code != STORE_OK || truncated || kind != PAGE_KIND_LEAF ||
            used < sizeof(DatabaseStoreLink)) {
            valid = false;
            break;
        }
        DatabaseStoreLink link;
        memcpy(&link, pageBytes, sizeof(link));
        if (link.offset != offset || link.chunkBytes != used - sizeof(link) ||
            link.chunkBytes == 0u || link.chunkBytes > length - offset) {
            valid = false;
            break;
        }
        memcpy(raw + offset, pageBytes + sizeof(link), link.chunkBytes);
        offset += link.chunkBytes;
        pageId = link.nextPage;
    }
    (discard) MemoryArena_free(Darkbase_arena(), pageBytes);
    valid = valid && offset == length && pageId == 0u &&
        Crc32_finalize(Crc32_update(CRC32_SEED, raw, length)) == root.crc;
    if (!valid || length < sizeof(DatabaseStoreCatalog)) {
        (discard) MemoryArena_free(Darkbase_arena(), raw);
        result.code = DATABASE_CORRUPT;
        THROW("Database_storeCatalogEntry: page chain or checksum rejected");
        return result;
    }
    DatabaseStoreCatalog catalog;
    memcpy(&catalog, raw, sizeof(catalog));
    if (memcmp(catalog.magic, DATABASE_STORE_CATALOG_MAGIC,
            sizeof(catalog.magic)) != 0 || catalog.version != DATABASE_STORE_VERSION ||
        (bytes) catalog.entityCount > (length - sizeof(catalog)) /
            sizeof(DatabaseStoreEntity)) {
        (discard) MemoryArena_free(Darkbase_arena(), raw);
        result.code = DATABASE_CORRUPT;
        THROW("Database_storeCatalogEntry: catalog header rejected");
        return result;
    }
    bytes recordOffset = sizeof(catalog);
    bool found = false;
    for (u32 i = 0u; i < catalog.entityCount; i++) {
        if (recordOffset > length || length - recordOffset < sizeof(DatabaseStoreEntity)) {
            valid = false;
            break;
        }
        DatabaseStoreEntity record;
        memcpy(&record, raw + recordOffset, sizeof(record));
        recordOffset += sizeof(record);
        if (record.stride == 0u ||
            memchr(record.name, '\0', sizeof(record.name)) == nullptr ||
            (bytes) record.rowCount > SIZE_MAX / record.stride) {
            valid = false;
            break;
        }
        bytes rowBytes = (bytes) record.rowCount * record.stride;
        if (rowBytes > length - recordOffset) {
            valid = false;
            break;
        }
        bytes indexBytes = (bytes) record.indexCount *
            sizeof(DatabaseStoreIndexRecord);
        if (record.indexCount != 0u &&
            (record.indexField[0] == '\0' || record.indexCount != record.rowCount ||
             record.indexOffset > record.stride ||
             sizeof(i32) > record.stride - record.indexOffset)) {
            valid = false;
            break;
        }
        if (indexBytes > length - recordOffset - rowBytes) {
            valid = false;
            break;
        }
        if (i == wantedIndex) {
            memcpy(result.name, record.name, sizeof(result.name));
            result.rowStride = record.stride;
            result.rowCount = record.rowCount;
            result.found = true;
            found = true;
        }
        recordOffset += rowBytes + indexBytes;
    }
    valid = valid && recordOffset == length;
    (discard) MemoryArena_free(Darkbase_arena(), raw);
    if (!valid) {
        memset(&result, 0, sizeof(result));
        result.code = DATABASE_CORRUPT;
        THROW("Database_storeCatalogEntry: catalog records rejected");
        return result;
    }
    if (!found) {
        memset(&result, 0, sizeof(result));
        result.code = DATABASE_ABSENT;
        THROW("Database_storeCatalogEntry: catalog index is absent");
        return result;
    }
    result.code = DATABASE_OK;
    return result;
}

/** STRING PROJECTIONS (the toString Law) */

/**
 * Formats a bounded value summary of the Database; null self formats as
 * "nullptr" and reports truncation through outTruncated when supplied.
 */
fn Database_toString(Database self, utf8 *dest, bytes cap, bool *outTruncated) {
    if (outTruncated)
        *outTruncated = false;
    if (dest == nullptr || cap == 0u)
        return;
    if (!self.pointer || self.pointer == FREED) {
        snprintf(dest, cap, "nullptr");
        return;
    }
    i32 written = snprintf(dest, cap, "Database(entities=%u)", Database_entityCount(self));
    if (written < 0 || (bytes) written >= cap) {
        if (outTruncated)
            *outTruncated = true;
    }
}

/**
 * Formats the Database's own fields into a bounded structure summary; null
 * self formats as "nullptr" and reports truncation when possible.
 */
fn Database_toStringStruct(Database self, utf8 *dest, bytes cap, bool *outTruncated) {
    if (outTruncated)
        *outTruncated = false;
    if (dest == nullptr || cap == 0u)
        return;
    if (!self.pointer || self.pointer == FREED) {
        snprintf(dest, cap, "nullptr");
        return;
    }
    i32 written = snprintf(dest, cap, "Database { entities=0x%llx, entityCount=%u, chunkBytes=%u, lastCode=%d }",
                           (u64) (pointer) Database_entities(self).pointer, Database_entityCount(self),
                           Database_chunkBytes(self), Database_lastCode(self));
    if (written < 0 || (bytes) written >= cap) {
        if (outTruncated)
            *outTruncated = true;
    }
}
