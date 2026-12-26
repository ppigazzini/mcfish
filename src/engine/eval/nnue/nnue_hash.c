#include "nnue_hash.h"

#include "nnue_architecture.h"
#include <stddef.h>

// AffineTransform and Clipped/SqrClippedReLU get_hash_value bases.
#define NNUE_AFFINE_BASE 0xCC03DAE4u
#define NNUE_CLIPPED_BASE 0x538D24C7u

// ---- feature transformer -----------------------------------------------------

// Implement combine_hash (nnue_feature_transformer.h): rotate-left-1 then xor.
static uint32_t combine_hash(const uint32_t *hashes, size_t count) {
    uint32_t hash = 0;
    for (size_t i = 0; i < count; ++i) {
        hash = (hash << 1) | (hash >> 31);
        hash ^= hashes[i];
    }
    return hash;
}

uint32_t nnue_feature_transformer_hash_value(void) {
    // ThreatFeatureSet = full_threats (0x2c41eaea), PairFeatureSet = pp_3wide
    // (0x5c80fa69), PSQFeatureSet = k32h3 (0xab005cef); OutputDimensions =
    // HalfDimensions = 1024. The combine order is upstream's: {threat, pair, psq}.
    static constexpr uint32_t FeatureSetHashes[3] = { 0x2c41eaeau, 0x5c80fa69u, 0xab005cefu };
    return combine_hash(FeatureSetHashes, 3) ^ ((uint32_t) NNUE_HALF_DIMENSIONS * 2u);
}

// ---- layer stack -------------------------------------------------------------

// Compute AffineTransform/AffineTransformSparseInput::get_hash_value(prevHash).
static uint32_t affine_hash_value(uint32_t prev, uint32_t out_dims) {
    uint32_t hv = NNUE_AFFINE_BASE + out_dims;
    hv ^= prev >> 1;
    hv ^= prev << 31;
    return hv;
}

uint32_t nnue_architecture_hash_value(void) {
    uint32_t hv = 0xEC42E90Du;
    hv ^= (uint32_t) NNUE_HALF_DIMENSIONS * 2u;  // TransformedFeatureDimensions * 2
    hv = affine_hash_value(hv, 32);              // fc_0, OutputDimensions = FC_0_OUTPUTS
    hv = NNUE_CLIPPED_BASE + hv;                 // ac_0
    hv = affine_hash_value(hv, 32);              // fc_1, FC_1_OUTPUTS
    hv = NNUE_CLIPPED_BASE + hv;                 // ac_1
    hv = affine_hash_value(hv, 1);               // fc_2
    return hv;
}

uint32_t nnue_network_hash_value(void) {
    return nnue_feature_transformer_hash_value() ^ nnue_architecture_hash_value()
         ^ NNUE_LAYER_STACK_TABLE_HASH;
}
