// Own the architecture hashes a .nnue header commits to. Each is a function of the
// network's shape alone, so a net built for another shape is refused at load.
//
// Every step is unsigned and wraps by design; the rotate in combine_hash is part of the
// definition.
//
// Golden: src/nnue/nnue_architecture.h (get_hash_value).

#ifndef MCFISH_NNUE_HASH_H
#define MCFISH_NNUE_HASH_H

#include <stdint.h>

// Compute FeatureTransformer::get_hash_value.
uint32_t nnue_feature_transformer_hash_value(void);

// Compute NetworkArchitecture::get_hash_value (nnue_architecture.h), the chained
// variant that threads prevHash through fc_0, ac_0, fc_1, ac_1, fc_2.
uint32_t nnue_architecture_hash_value(void);

// Tag the layer-stack table that follows the header, and fold into Network::hash
// (network.h LayerStackTableHash).
enum : uint32_t { NNUE_LAYER_STACK_TABLE_HASH = 0x5A7AB1E5u };

// Compute Network::hash (network.h): the evaluation-function structure hash
// embedded in the file header. This is the value a load compares against.
uint32_t nnue_network_hash_value(void);

#endif  // MCFISH_NNUE_HASH_H
