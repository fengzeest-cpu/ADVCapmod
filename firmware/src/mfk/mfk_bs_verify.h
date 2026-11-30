#ifndef MFKEY_BS_VERIFY_H
#define MFKEY_BS_VERIFY_H

// Bit-sliced verification for all attack types (mfkey32, static_nested,
// static_encrypted). Processes 32 candidate LFSR states in parallel using
// SWAR (SIMD Within A Register) techniques.

#include "mfk_types.h"
#include <stdint.h>
#include <stdbool.h>

#define BS_BATCH_SIZE 32

// BsCandidateBatch / Crypto1BitSlice 定义见 mfk_types.h

// Initialize empty batch
static inline void bs_batch_init(BsCandidateBatch* batch) {
    batch->count = 0;
}

// Add candidate to batch
// Returns true if batch is now full (caller should verify and reset)
static inline bool bs_batch_add(BsCandidateBatch* batch, uint32_t odd, uint32_t even) {
    if(batch->count < BS_BATCH_SIZE) {
        batch->odd[batch->count] = odd;
        batch->even[batch->count] = even;
        batch->count++;
    }
    return batch->count >= BS_BATCH_SIZE;
}

// Initialize bitsliced state from candidate batch (transpose scalar → SWAR)
// Call once before dispatching to any verification kernel
void bs_init_from_candidates(Crypto1BitSlice* bs, const BsCandidateBatch* batch);

// Verify batch of up to 32 candidates against nonce data
// bs: pre-initialized bitsliced state (from bs_init_from_candidates)
// alive: lane mask with zero-states already rejected
// Returns bitmask where bit i is set if candidate i is valid
uint32_t bs_verify_batch_32(Crypto1BitSlice* bs, MfClassicNonce* nonce, uint32_t alive);

// Extract key from valid lane (unified for all attack types)
// lane = __builtin_ctz(valid_mask) to get first valid lane
void bs_extract_key(const BsCandidateBatch* batch, int lane, MfClassicNonce* nonce);


#endif // MFKEY_BS_VERIFY_H
