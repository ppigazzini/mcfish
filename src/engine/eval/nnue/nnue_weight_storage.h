// Own the NNUE weight storage and the loaded-net identity.
//
// Split out of network.c so the inference path and the file-I/O path share one
// owner without importing each other: the parse writes the weights straight into
// these buffers and inference reads from the same memory, and owning them here
// keeps that split acyclic.
//
// The feature transformer is ~106 MiB of SIMD-permuted weights; each per-bucket
// affine stack holds fc_0/fc_1/fc_2 biases and weights. Every block is zeroed and
// at least 64-byte aligned, which is what lets the parse form typed views by
// casting the base pointer.
//
// Golden: src/nnue/network.cpp.

#ifndef MCFISH_NNUE_WEIGHT_STORAGE_H
#define MCFISH_NNUE_WEIGHT_STORAGE_H

#include "nnue_architecture.h"

#include <stddef.h>
#include <stdint.h>

// Name the two arrays an affine layer stores, so a call site reads as
// NNUE_LAYER_BIASES rather than 0.
typedef enum : uint8_t {
    NNUE_LAYER_BIASES = 0,
    NNUE_LAYER_WEIGHTS = 1,
    NNUE_LAYER_PARTS = 2,
} NnueLayerPart;

// ---- loaded-net identity -----------------------------------------------------

// Record the name of the net just loaded, truncated to the fixed 256-byte buffer, as
// the EvalFile option itself is.
void nnue_set_loaded_state(const char *current, size_t current_len);

// Report whether the loaded net's name equals TARGET.
bool nnue_equal_current_name(const char *target, size_t target_len);

// ---- weight storage ----------------------------------------------------------

// Return the feature-transformer block, allocating (or re-allocating on a size
// change) N zeroed, 64-byte-aligned bytes. Return nullptr when N is 0 or the
// allocation fails; the caller must then reject the net rather than proceed.
[[nodiscard]] uint8_t *nnue_ft_storage(size_t n);

// Return one affine layer's block, allocating N zeroed, 64-byte-aligned bytes on
// first use. Return nullptr on a bad index or a failed allocation.
[[nodiscard]] uint8_t *nnue_layer_storage(size_t bucket, size_t idx, NnueLayerPart part, size_t n);

// Hold the addresses of one net in memory. A block no loaded net has filled is null.
// `layers` comes first: an evaluation indexes it by bucket, and offset zero is one
// instruction less.
typedef struct {
    uint8_t *layers[NNUE_LAYER_STACKS][NNUE_LAYERS_PER_STACK][NNUE_LAYER_PARTS];
    uint8_t *ft;
} NnueWeights;

// Return the net the parse fills. The address holds for the life of the process, and
// the blocks behind it change only while no search runs.
const NnueWeights *nnue_weights_loaded(void);

// Return NODE's own copy of the loaded net, made on the first call for the node, or
// nullptr when it cannot be allocated. Call on a thread bound to NODE: the pages land
// where they are first written.
//
// Node 0's copy replaces the loaded net, whose pages sit wherever the loader ran, so a
// pool on one node still holds one net.
[[nodiscard]] const NnueWeights *nnue_weights_on_node(size_t node);

// Report whether NODE has the net in its own memory. The loaded one counts as node 0's.
bool nnue_weights_are_on_node(size_t node);

// Write the loaded net into every copy, keeping the addresses the workers hold. Return
// false when a copy lacks a block the new net has and it cannot be allocated.
[[nodiscard]] bool nnue_weights_refresh_copies(void);

// Free every copy but node 0's, which is the loaded net. No worker may still hold one.
void nnue_weights_drop_copies(void);

// Hold the loaded net's layer-stack table (network.h layerStackFallback,
// layerStackIndex, storedLayerStacks): STORED stacks are in the file, FALLBACK names
// for every raw stack the raw stack whose weights it uses, and INDEX maps a raw stack
// straight to its stored ordinal. Every INDEX entry is < STORED.
typedef struct {
    uint32_t stored;
    uint16_t fallback[NNUE_RAW_LAYER_STACKS];
    uint16_t index[NNUE_RAW_LAYER_STACKS];
} NnueLayerStackTable;

// Install TABLE as the loaded net's. Call only once the whole file has parsed, so a
// rejected net leaves the resident one's table in place.
void nnue_set_layer_stack_table(const NnueLayerStackTable *table);
const NnueLayerStackTable *nnue_layer_stack_table(void);

// Release every block, every copy included, and forget the loaded-net identity. A subsequent load
// re-allocates.
void nnue_weight_storage_free(void);

#endif  // MCFISH_NNUE_WEIGHT_STORAGE_H
