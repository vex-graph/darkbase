#ifndef DARKBASE_PAGE_PAGE_H
#define DARKBASE_PAGE_PAGE_H

#include "vex.h"

/**
 * page/page.h, the page: the unit of durability, checksumming and addressing.
 *
 * A store file is a sequence of fixed-size pages. Nothing is read or written in
 * units smaller than one page, so a page is also the unit of EVERYTHING that has to
 * agree: the seal, the write, and the recovery decision.
 *
 * The seal is a CRC32 over the header (excluding the seal field) plus the in-use
 * payload. It deliberately covers the page's own ID and size, so a page whose
 * ID changed without resealing, or which is read back as a different size, fails
 * verification instead of being silently accepted as valid data. The caller checks
 * the admitted ID against its expected file location; Page has no offset context.
 *
 * Sizing: the page size is chosen once by the store, is a power of two within
 * [PAGE_SIZE_MIN, PAGE_SIZE_MAX], and is recorded in the page header so a mismatch
 * is detected rather than assumed away. The page owns NO memory: it borrows storage
 * the caller supplies (arena, mapping, or a stack buffer in a test).
 *
 * Not offered: variable page sizes inside one file, in-place record edits (a sealed
 * page is immutable until it is reset), compression, encryption, or any claim about
 * what the payload means. Addressing a record inside a page belongs to the table
 * that owns the page, not to the page.
 */

#define PAGE_MAGIC          0x47505856u   /* the bytes 'V','X','P','G' in memory order */
#define PAGE_SIZE_DEFAULT   4096u
#define PAGE_SIZE_MIN        512u
#define PAGE_SIZE_MAX      65536u
/**
 * magic, id, kind, used, size, two reserved words, then the seal LAST so the sealed
 * span is contiguous from byte zero: header[0..28) plus the payload.
 */
#define PAGE_HEADER_BYTES     32u
#define PAGE_SEAL_OFFSET      28u

/**
 * PAGE_INVALID    - null storage, an illegal size, or a bad argument
 * PAGE_BAD_SEAL   - the checksum does not match: the page is damaged
 * PAGE_FULL       - the payload would not fit; nothing was appended
 * PAGE_NOT_SEALED - the operation needs a sealed page
 * PAGE_SEALED     - the page is sealed and therefore immutable
 */
typedef enum PageCode {
    PAGE_OK = 0,
    PAGE_INVALID = 1,
    PAGE_BAD_SEAL = 2,
    PAGE_FULL = 3,
    PAGE_NOT_SEALED = 4,
    PAGE_SEALED = 5,
} PageCode;

/**
 * PAGE_KIND_FREE     - released: reusable by the free list
 * PAGE_KIND_LEAF     - holds records
 * PAGE_KIND_BRANCH   - holds child page ids
 * PAGE_KIND_OVERFLOW - the tail of a value too i64 for its row
 * PAGE_KIND_CATALOG  - schema and identity rows
 */
typedef enum PageKind {
    PAGE_KIND_FREE = 0,
    PAGE_KIND_LEAF = 1,
    PAGE_KIND_BRANCH = 2,
    PAGE_KIND_OVERFLOW = 3,
    PAGE_KIND_CATALOG = 4,
} PageKind;

/**
 * u8 *bytes    - borrowed page storage (PAGE size bytes)
 * u32 size     - the store's page size, power of two
 * u32 id       - this page's number within the file (sealed in)
 * u32 kind     - PageKind
 * u32 used     - in-use payload bytes (mirrors the header field)
 * i32 lastCode - last PageCode refusal
 * bool sealed  - the seal field is valid
 * bool dirty   - the caller has changed bytes since the last seal
 */
;;CLASSNAME("Page")
CLASS(Page) {
    u8 *bytes;
    u32 size;
    u32 id;
    u32 kind;
    u32 used;
    i32 lastCode;
    bool sealed;
    bool dirty;
};

static inline Page Page_null()
{
    Page out;
    out.id = 0;
    out.pointer = nullptr;
    return out;
}


/** Is this a legal page size for a store to choose? */
bool Page_sizeValid(u32 size);

/**
 * Arity constructors: Page_0 has no storage; Page_2 binds borrowed storage of
 * `size` bytes without changing them or admitting their header. Null on refusal.
 * The caller retains the full live buffer and externally serializes all access.
 */
Page Page_0();
Page Page_2(u8 *bytes, u32 size);
#define Page(...) CONSTRUCTOR_DISPATCH(Page, __VA_ARGS__)
#define Page_zero() Page_0()

fn Page_free(Page *self);

/** Start a page in place: zero it, write its header, clear the payload. Unsealed. */
PageCode Page_format(Page self, u32 id, u32 kind);
/** Reuse a page: same id, new kind, payload cleared, unsealed. */
PageCode Page_reset(Page self, u32 kind);
/**
 * Append payload bytes. Refuses with PAGE_FULL when they do not fit, and in that
 * case appends NOTHING, there is no partial append.
 */
PageCode Page_append(Page self, const u8 *src, u32 length);
/** Store the seal. A sealed page is immutable until it is reset. */
PageCode Page_seal(Page self);
/**
 * Cold byte verification, independent of cached id/kind/used/sealed/dirty. INVALID
 * for illegal binding size, magic, stored size, used, kind or nonzero reserved
 * words; BAD_SEAL for a checksum mismatch. Never mutates bytes or cached state.
 */
PageCode Page_verify(Page self);
/**
 * Cold admission of existing bytes: verify first, then adopt stored id/kind/used,
 * set sealed=true, dirty=false and lastCode=PAGE_OK. On refusal return the code
 * without changing ANY cached state (including lastCode) or bytes. Caller checks
 * the admitted ID against the expected file location before using the payload.
 */
PageCode Page_load(Page self);

PageCode    Page_code(Page self);
u8    *Page_payload(Page self); /** borrowed, Page_used bytes i64 */
const u8 *Page_payloadOf(Page self);
u32    Page_used(Page self);
u32    Page_capacity(Page self); /** size minus the header */
u32    Page_freeSpace(Page self);
u32    Page_id(Page self);
u32    Page_kind(Page self);
u32    Page_size(Page self);
u32    Page_sealValue(Page self); /** 0 while unsealed */
bool        Page_isSealed(Page self);
bool        Page_isDirty(Page self);
fn        Page_markClean(Page self); /** the caller flushed it */

string Page_codeName(PageCode code);
string Page_kindName(u32 kind);

bool Page_toString(Page self, utf8 *dest, bytes capacity, bool *outTruncated);
bool Page_toStringStruct(Page self, utf8 *dest, bytes capacity, bool *outTruncated);

#endif
