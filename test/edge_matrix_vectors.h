#ifndef DARKBASE_TEST_EDGE_MATRIX_VECTORS_H
#define DARKBASE_TEST_EDGE_MATRIX_VECTORS_H

#include "vex.h"

#define EDGE_DARKBASE_PAIRWISE_COUNT 38u

/**
 * Generated t=2 pairwise covering array for preset 'darkbase'.
 * Full (2+e)^k space: 2000 | 2^k core: 32 | pairwise vectors: 38.
 *
 * u8 pageOpMode      - 0=off_empty, 1=on_read_write, 2=oob_page_id, 3=corrupt_magic, 4=zero_buf
 * u8 walModeMode     - 0=off_none, 1=on_append_sync, 2=truncated_record, 3=bad_crc
 * u8 storeKeyMode    - 0=off_empty, 1=on_ascii_key, 2=nullptr, 3=oversize_key, 4=missing_key
 * u8 protocolMsgMode - 0=off_empty, 1=on_valid_frame, 2=truncated_hdr, 3=bad_opcode, 4=huge_len
 * u8 txnStateMode    - 0=off_idle, 1=on_commit, 2=abort_rollback, 3=double_commit
 */
typedef struct DarkbaseEdgeVector {
    u8 pageOpMode;
    u8 walModeMode;
    u8 storeKeyMode;
    u8 protocolMsgMode;
    u8 txnStateMode;
} DarkbaseEdgeVector;

/**
 * Covering array of 38 t=2 pairwise vectors for preset 'darkbase'.
 */
static const DarkbaseEdgeVector g_darkbaseEdgePairwise[EDGE_DARKBASE_PAIRWISE_COUNT] = {
    { 3, 3, 0, 4, 0 },
    { 2, 0, 3, 1, 3 },
    { 0, 1, 2, 4, 2 },
    { 1, 2, 0, 2, 1 },
    { 1, 1, 4, 3, 0 },
    { 4, 0, 1, 3, 1 },
    { 4, 3, 2, 2, 3 },
    { 0, 2, 1, 1, 0 },
    { 4, 2, 4, 0, 2 },
    { 2, 3, 1, 0, 1 },
    { 3, 2, 1, 3, 3 },
    { 0, 3, 3, 2, 2 },
    { 3, 1, 3, 1, 1 },
    { 2, 1, 0, 2, 0 },
    { 1, 2, 4, 4, 3 },
    { 3, 0, 2, 2, 2 },
    { 1, 1, 3, 0, 3 },
    { 3, 0, 2, 0, 0 },
    { 0, 0, 0, 4, 1 },
    { 4, 3, 2, 1, 1 },
    { 4, 3, 3, 4, 0 },
    { 1, 0, 0, 3, 2 },
    { 0, 3, 4, 3, 3 },
    { 2, 2, 4, 1, 2 },
    { 2, 2, 2, 3, 0 },
    { 1, 1, 1, 2, 1 },
    { 1, 3, 3, 1, 2 },
    { 0, 0, 4, 4, 1 },
    { 0, 1, 1, 4, 2 },
    { 4, 0, 0, 0, 3 },
    { 4, 1, 3, 3, 2 },
    { 3, 2, 4, 1, 1 },
    { 1, 2, 2, 4, 0 },
    { 3, 0, 0, 1, 2 },
    { 0, 3, 4, 0, 0 },
    { 2, 2, 3, 0, 0 },
    { 2, 2, 0, 4, 0 },
    { 4, 1, 4, 2, 1 }
};

#endif
