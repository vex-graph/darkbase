#include "vex.h"
#include "page/page.h"
#include <stdio.h>
#include <string.h>
#include "oop/darkbase_type.h"
#include "nio/mem.h"
#include "util/crc32.h"
#include "nio/darkbase_memory.h"

;;DEFINITION
/** The page is where a store's durability, its checksumming and its addressing all
 * meet, so it is deliberately the smallest thing that can be written, sealed and
 * verified as one unit. Nothing here knows what a record is: the table that owns the
 * page decides how to lay its payload out, and the page's job is to make one page of
 * bytes either provably intact or provably not.
 *
 * The seal covers the header (excluding the seal field itself) and the in-use
 * payload, which deliberately includes the page's own ID and the store's page size.
 * That is what makes a misplaced page detectable: the caller compares its admitted
 * ID with the expected offset. An ID changed without resealing, or bytes read back
 * under a different page size, fail verification instead of handing the caller
 * plausible garbage.
 *
 * The page owns no memory. It borrows storage from the caller, an arena block, a
 * mapping window, or a stack buffer in a test, so a page can be sealed straight
 * where it lives rather than being copied somewhere to be checked. Computing the
 * checksum inline is not an optimisation to be deferred: the seal has to exist before
 * the bytes are made durable, so a background worker could only seal after the fact.
 *
 * A sealed page is immutable until reset. There is no in-place record edit, because
 * an edit after sealing would either invalidate the seal or force a re-seal of bytes
 * that are already durable. Binding does not touch existing bytes. Cold load first
 * verifies their stored length and seal, then adopts header state atomically under
 * caller-owned serialization; a refusal leaves cached state and bytes intact. */
;;OVERVIEW
/** ========================================================================
 * CLASS: Page (page/page.c)
 * STRUCT FIELDS (Mirroring page/page.h)
 *   u8 *bytes      borrowed page storage, `size` bytes (never owned)
 *   u32 size       the store's page size, power of two (sealed in)
 *   u32 id         this page's number within the file (sealed in)
 *   u32 kind       PageKind
 *   u32 used       admitted in-use payload bytes
 *   i32 lastCode    last PageCode refusal
 *   bool sealed         the seal field is valid
 *   bool dirty          caller changed bytes since the last seal
 *
 * LAYOUT (byte-native, memory order, little-endian host floor)
 *   [0]  u32 magic      PAGE_MAGIC
 *   [4]  u32 id
 *   [8]  u32 kind
 *   [12] u32 used       in-use payload bytes
 *   [16] u32 size       the store's page size
 *   [20] u32 reserved
 *   [24] u32 reserved
 *   [28] u32 seal       CRC32 over bytes [0..28) and the used payload
 *   [32..] payload
 *
 * FUNCTION REGISTRY (exports)
 *   Constructors / lifecycle:
 *     Page Page_0()
 *     Page Page_2(u8 *bytes, u32 size)
 *     fn Page_free(Page *self)
 *     bool Page_sizeValid(u32 size)
 *   Writing / admission:
 *     PageCode Page_format(Page self, u32 id, u32 kind)
 *     PageCode Page_reset(Page self, u32 kind)
 *     PageCode Page_append(Page self, const u8 *src, u32 length)
 *     PageCode Page_seal(Page self)
 *     PageCode Page_verify(Page self)
 *     PageCode Page_load(Page self)
 *   Accessors:
 *     PageCode Page_code(Page self)
 *     u8 *Page_payload(Page self)
 *     const u8 *Page_payloadOf(Page self)
 *     u32 Page_used(Page self)
 *     u32 Page_capacity(Page self)
 *     u32 Page_freeSpace(Page self)
 *     u32 Page_id(Page self)
 *     u32 Page_kind(Page self)
 *     u32 Page_size(Page self)
 *     u32 Page_sealValue(Page self)
 *     bool Page_isSealed(Page self)
 *     bool Page_isDirty(Page self)
 *     fn Page_markClean(Page self)
 *   Naming / projections:
 *     string Page_codeName(PageCode code)
 *     string Page_kindName(u32 kind)
 *     bool Page_toString(Page self, utf8 *dest, bytes capacity,
 *                        bool *outTruncated)
 *     bool Page_toStringStruct(Page self, utf8 *dest, bytes capacity,
 *                              bool *outTruncated)
 * PRIVATE HELPERS
 *   static fn putU32(u8 *out, u32 value), memory-order encoder
 *   static u32 getU32(const u8 *in), memory-order decoder
 *   static u8 *payloadBytes(Page self), borrowed payload area
 *   static u32 computeSeal(Page self, u32 used), bounded CRC
 *   static fn writeHeader(Page self), initialize an unsealed header
 *   static Page allocPage(), allocate only the Page owner
 *   static bool writeNull(utf8 *dest, bytes capacity, bool *outTruncated)
 *    , bounded null-owner projection
 * CONTRACT: null storage, an illegal size, a bad argument, an overflowing append, a
 * mutation of a sealed page and a damaged page are each refused through THROW with
 * the page left as it was found. `Page_verify` never crashes on arbitrary bytes: a
 * wrong magic, size, bounds, kind or reserved word is INVALID, a wrong checksum is
 * BAD_SEAL. Verification uses stored used, never the cached length. Load preserves
 * all cached fields on failure; on success it adopts id/kind/used, marks sealed and
 * clean and clears lastCode. Caller checks ID/location and excludes concurrent
 * mutation/destruction; borrowed storage must remain live and fully sized.
 * ======================================================================== */

static fn putU32(u8 *out, u32 value) {
    out[0] = (u8) value;
    out[1] = (u8) (value >> 8);
    out[2] = (u8) (value >> 16);
    out[3] = (u8) (value >> 24);
}

static u32 getU32(const u8 *in) {
    return (u32) in[0] | ((u32) in[1] << 8) | ((u32) in[2] << 16) |
           ((u32) in[3] << 24);
}

bool Page_sizeValid(u32 size) {
    if (size < PAGE_SIZE_MIN || size > PAGE_SIZE_MAX)
        return false;
    return (size & (size - 1u)) == 0u;
}

;;GETTER
static inline u8 *Page_bytes(Page self)
{
    PageData *d = self.pointer;
    return (*d).bytes;
}
;;SETTER
static inline fn Page_setBytes(Page self, u8 *bytes)
{
    PageData *d = self.pointer;
    (*d).bytes = bytes;
}
;;SETTER
static inline fn Page_setSize(Page self, u32 size)
{
    PageData *d = self.pointer;
    (*d).size = size;
}
;;SETTER
static inline fn Page_setId(Page self, u32 id)
{
    PageData *d = self.pointer;
    (*d).id = id;
}
;;SETTER
static inline fn Page_setKind(Page self, u32 kind)
{
    PageData *d = self.pointer;
    (*d).kind = kind;
}
;;SETTER
static inline fn Page_setUsed(Page self, u32 used)
{
    PageData *d = self.pointer;
    (*d).used = used;
}
;;GETTER
static inline u32 Page_lastCode(Page self)
{
    PageData *d = self.pointer;
    return (*d).lastCode;
}
;;SETTER
static inline fn Page_setLastCode(Page self, u32 code)
{
    PageData *d = self.pointer;
    (*d).lastCode = code;
}
;;GETTER
static inline bool Page_sealed(Page self)
{
    PageData *d = self.pointer;
    return (*d).sealed;
}
;;SETTER
static inline fn Page_setSealed(Page self, bool sealed)
{
    PageData *d = self.pointer;
    (*d).sealed = sealed;
}
;;GETTER
static inline bool Page_dirty(Page self)
{
    PageData *d = self.pointer;
    return (*d).dirty;
}
;;SETTER
static inline fn Page_setDirty(Page self, bool dirty)
{
    PageData *d = self.pointer;
    (*d).dirty = dirty;
}

static u8 *payloadBytes(Page self) {
    return Page_bytes(self) + PAGE_HEADER_BYTES;
}

static u32 computeSeal(Page self, u32 used) {
    u32 crc = Crc32_update(CRC32_SEED, Page_bytes(self), PAGE_SEAL_OFFSET);
    return Crc32_finalize(Crc32_update(crc, payloadBytes(self), used));
}

static fn writeHeader(Page self) {
    u8 *b = Page_bytes(self);
    putU32(b + 0u, PAGE_MAGIC);
    putU32(b + 4u, Page_id(self));
    putU32(b + 8u, Page_kind(self));
    putU32(b + 12u, 0u);
    putU32(b + 16u, Page_size(self));
    putU32(b + 20u, 0u);
    putU32(b + 24u, 0u);
    putU32(b + PAGE_SEAL_OFFSET, 0u);
}

;;CONSTRUCTOR
static Page allocPage() {
    PageData *d = (PageData*) MemoryArena_alloc(Darkbase_arena(), TYPE_DB_PAGE_SINGLETON, sizeof(PageData));
    if (d == nullptr) {
        THROW("Page: allocation refused");
        return Page_null();
    }
    memset(d, 0, sizeof(*d));
    Page self = Page_null();
    self.id = TYPE_DB_PAGE_SINGLETON;
    self.pointer = d;
    return self;
}

Page Page_0()
{
    return allocPage();
}

Page Page_2(u8 *bytes, u32 size) {
    if (bytes == nullptr || !Page_sizeValid(size)) {
        THROW("Page_2: null storage or an illegal page size");
        return Page_null();
    }
    Page self = allocPage();
    if (!self.pointer || self.pointer == FREED)
        return Page_null();
    Page_setBytes(self, bytes);
    Page_setSize(self, size);
    return self;
}

fn Page_free(Page *self) {
    if (!self)
        return;
    Page h = *self;
    if (!h.pointer || h.pointer == FREED)
        return;
    (discard) Object_free(*self);
}

PageCode Page_format(Page self, u32 id, u32 kind) {
    if (!self.pointer || self.pointer == FREED || Page_bytes(self) == nullptr) {
        THROW("Page_format: no storage is bound");
        return PAGE_INVALID;
    }
    if (kind > PAGE_KIND_CATALOG) {
        THROW("Page_format: unknown page kind");
        Page_setLastCode(self, PAGE_INVALID);
        return PAGE_INVALID;
    }
    Page_setId(self, id);
    Page_setKind(self, kind);
    Page_setUsed(self, 0u);
    Page_setSealed(self, false);
    Page_setDirty(self, true);
    memset(Page_bytes(self), 0, Page_size(self));
    writeHeader(self);
    Page_setLastCode(self, PAGE_OK);
    return PAGE_OK;
}

PageCode Page_reset(Page self, u32 kind) {
    if (!self.pointer || self.pointer == FREED || Page_bytes(self) == nullptr) {
        THROW("Page_reset: no storage is bound");
        return PAGE_INVALID;
    }
    return Page_format(self, Page_id(self), kind);
}

PageCode Page_append(Page self, const u8 *src, u32 length) {
    if (!self.pointer || self.pointer == FREED || Page_bytes(self) == nullptr) {
        THROW("Page_append: no storage is bound");
        return PAGE_INVALID;
    }
    if ((src == nullptr && length != 0u)) {
        THROW("Page_append: null source with a nonzero length");
        Page_setLastCode(self, PAGE_INVALID);
        return PAGE_INVALID;
    }
    if (Page_sealed(self)) {
        THROW("Page_append: the page is sealed and immutable");
        Page_setLastCode(self, PAGE_SEALED);
        return PAGE_SEALED;
    }
    u32 capacity = Page_size(self) - PAGE_HEADER_BYTES;
    u32 used = Page_used(self);
    if (length > capacity - used) {
        THROW("Page_append: the payload does not fit this page");
        Page_setLastCode(self, PAGE_FULL);
        return PAGE_FULL;
    }
    if (length > 0u)
        memcpy(payloadBytes(self) + used, src, length);
    used += length;
    Page_setUsed(self, used);
    Page_setDirty(self, true);
    putU32(Page_bytes(self) + 12u, used);
    Page_setLastCode(self, PAGE_OK);
    return PAGE_OK;
}

PageCode Page_seal(Page self) {
    if (!self.pointer || self.pointer == FREED || Page_bytes(self) == nullptr) {
        THROW("Page_seal: no storage is bound");
        return PAGE_INVALID;
    }
    putU32(Page_bytes(self) + PAGE_SEAL_OFFSET, computeSeal(self, Page_used(self)));
    Page_setSealed(self, true);
    Page_setDirty(self, false);
    Page_setLastCode(self, PAGE_OK);
    return PAGE_OK;
}

PageCode Page_verify(Page self) {
    u32 size = (!self.pointer || self.pointer == FREED) ? 0u : Page_size(self);
    const u8 *bytes = (!self.pointer || self.pointer == FREED) ? nullptr : Page_bytes(self);
    if (!self.pointer || self.pointer == FREED || bytes == nullptr || !Page_sizeValid(size)) {
        THROW("Page_verify: no storage is bound");
        return PAGE_INVALID;
    }
    if (getU32(bytes + 0u) != PAGE_MAGIC) {
        THROW("Page_verify: the page magic does not match");
        return PAGE_INVALID;
    }
    u32 storedSize = getU32(bytes + 16u);
    if (storedSize != size || !Page_sizeValid(storedSize)) {
        THROW("Page_verify: the page size does not match this store");
        return PAGE_INVALID;
    }
    u32 used = getU32(bytes + 12u);
    if (used > size - PAGE_HEADER_BYTES) {
        THROW("Page_verify: the recorded payload length cannot fit the page");
        return PAGE_INVALID;
    }
    if (getU32(bytes + 8u) > PAGE_KIND_CATALOG ||
        getU32(bytes + 20u) != 0u || getU32(bytes + 24u) != 0u) {
        THROW("Page_verify: unknown kind or nonzero reserved header words");
        return PAGE_INVALID;
    }
    if (getU32(bytes + PAGE_SEAL_OFFSET) != computeSeal(self, used)) {
        THROW("Page_verify: the page seal does not match its bytes");
        return PAGE_BAD_SEAL;
    }
    return PAGE_OK;
}

PageCode Page_load(Page self) {
    PageCode code = Page_verify(self);
    if (code != PAGE_OK)
        return code;
    const u8 *bytes = Page_bytes(self);
    Page_setId(self, getU32(bytes + 4u));
    Page_setKind(self, getU32(bytes + 8u));
    Page_setUsed(self, getU32(bytes + 12u));
    Page_setSealed(self, true);
    Page_setDirty(self, false);
    Page_setLastCode(self, PAGE_OK);
    return PAGE_OK;
}

PageCode Page_code(Page self)
{
    return (!self.pointer || self.pointer == FREED) ? PAGE_INVALID : (PageCode) Page_lastCode(self);
}
u8 *Page_payload(Page self)
{
    return (!self.pointer || self.pointer == FREED) || Page_bytes(self) == nullptr ? nullptr : payloadBytes(self);
}
const u8 *Page_payloadOf(Page self)
{
    return (!self.pointer || self.pointer == FREED) || Page_bytes(self) == nullptr ? nullptr : payloadBytes(self);
}
u32 Page_used(Page self)
{
    PageData *d = self.pointer;
    return (!d || d == FREED) ? 0u : (*d).used;
}
u32 Page_capacity(Page self)
{
    return (!self.pointer || self.pointer == FREED) ? 0u : Page_size(self) - PAGE_HEADER_BYTES;
}
u32 Page_freeSpace(Page self)
{
    return (!self.pointer || self.pointer == FREED) ? 0u : Page_capacity(self) - Page_used(self);
}
u32 Page_id(Page self)
{
    PageData *d = self.pointer;
    return (!d || d == FREED) ? 0u : (*d).id;
}
u32 Page_kind(Page self)
{
    PageData *d = self.pointer;
    return (!d || d == FREED) ? 0u : (*d).kind;
}
u32 Page_size(Page self)
{
    PageData *d = self.pointer;
    return (!d || d == FREED) ? 0u : (*d).size;
}
u32 Page_sealValue(Page self) {
    return (!self.pointer || self.pointer == FREED) || Page_bytes(self) == nullptr ? 0u : getU32(Page_bytes(self) + PAGE_SEAL_OFFSET);
}
bool Page_isSealed(Page self)
{
    return (self.pointer && self.pointer != FREED) && Page_sealed(self);
}
bool Page_isDirty(Page self)
{
    return (self.pointer && self.pointer != FREED) && Page_dirty(self);
}
fn Page_markClean(Page self)
{
    if ((self.pointer && self.pointer != FREED))
        Page_setDirty(self, false);
}

string Page_codeName(PageCode code) {
    switch (code) {
        case PAGE_OK:         return "ok";
        case PAGE_INVALID:    return "invalid";
        case PAGE_BAD_SEAL:   return "bad-seal";
        case PAGE_FULL:       return "full";
        case PAGE_NOT_SEALED: return "not-sealed";
        case PAGE_SEALED:     return "sealed";
        default:              return "unknown";
    }
}

string Page_kindName(u32 kind) {
    switch (kind) {
        case PAGE_KIND_FREE:     return "free";
        case PAGE_KIND_LEAF:     return "leaf";
        case PAGE_KIND_BRANCH:   return "branch";
        case PAGE_KIND_OVERFLOW: return "overflow";
        case PAGE_KIND_CATALOG:  return "catalog";
        default:                 return "unknown";
    }
}

static bool writeNull(utf8 *dest, bytes capacity, bool *outTruncated) {
    string text = "nullptr";
    bytes length = strlen(text);
    bool cut = length + 1u > capacity;
    bytes copy = cut ? capacity - 1u : length;
    if (capacity > 0u) {
        memcpy(dest, text, copy);
        dest[copy] = '\0';
    }
    if (outTruncated != nullptr)
        *outTruncated = cut;
    return !cut;
}

bool Page_toString(Page self, utf8 *dest, bytes capacity, bool *outTruncated) {
    if (dest == nullptr || capacity == 0u) {
        if (outTruncated != nullptr)
            *outTruncated = true;
        return false;
    }

    if (!self.pointer || self.pointer == FREED)
        return writeNull(dest, capacity, outTruncated);
    i32 written = snprintf(dest, capacity, "Page(id=%u, kind=%s, used=%u/%u, sealed=%d)",
                           Page_id(self), Page_kindName(Page_kind(self)), Page_used(self),
                           Page_capacity(self), Page_isSealed(self) ? 1 : 0);
    bool cut = written < 0 || (bytes) written >= capacity;
    if (outTruncated != nullptr)
        *outTruncated = cut;
    return !cut;
}

bool Page_toStringStruct(Page self, utf8 *dest, bytes capacity, bool *outTruncated) {
    if (dest == nullptr || capacity == 0u) {
        if (outTruncated != nullptr)
            *outTruncated = true;
        return false;
    }

    if (!self.pointer || self.pointer == FREED)
        return writeNull(dest, capacity, outTruncated);
    i32 written = snprintf(dest, capacity,
                           "Page{bytes=%p, size=%u, id=%u, kind=%s, used=%u, lastCode=%s, "
                           "sealed=%d, dirty=%d, free=%u, seal=%u}",
                           (any) Page_bytes(self), Page_size(self), Page_id(self),
                           Page_kindName(Page_kind(self)), Page_used(self),
                           Page_codeName(Page_code(self)), Page_isSealed(self) ? 1 : 0,
                           Page_isDirty(self) ? 1 : 0, Page_freeSpace(self), Page_sealValue(self));
    bool cut = written < 0 || (bytes) written >= capacity;
    if (outTruncated != nullptr)
        *outTruncated = cut;
    return !cut;
}
