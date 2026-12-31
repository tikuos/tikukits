/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_model.h - static mixed-operator quantized model execution.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIKU_KITS_ML_MODEL_H_
#define TIKU_KITS_ML_MODEL_H_
#include <kernel/compute/nn/tiku_nn_add.h>
#include <kernel/compute/nn/tiku_nn_softmax.h>
#include "../operators/tiku_kits_ml_cnn.h"

/** @brief Operators supported by the int8 model executor. */
typedef enum {
    TIKU_KITS_ML_LAYER_DENSE = 0,
    TIKU_KITS_ML_LAYER_CONV2D = 1,
    TIKU_KITS_ML_LAYER_POOL2D = 2,
    TIKU_KITS_ML_LAYER_RESHAPE = 3,
    TIKU_KITS_ML_LAYER_DEPTHWISE = 4,
    TIKU_KITS_ML_LAYER_ADD = 5,
    TIKU_KITS_ML_LAYER_SOFTMAX = 6
} tiku_kits_ml_layer_kind_t;

/* Where a layer takes a tensor from: 0 is the layer before it, and for the first
 * layer the model's input; TIKU_KITS_ML_OUTPUT(n) is layer n, an earlier one,
 * counted from 0; TIKU_KITS_ML_INPUT is the model's input. */
#define TIKU_KITS_ML_OUTPUT(n) ((uint32_t)(n) + 1U)
#define TIKU_KITS_ML_INPUT     UINT32_MAX

/** @brief The sum of a layer's input, which is a, and another tensor of the same
 *         shape. */
typedef struct {
    tiku_kits_ml_shape_t shape;
    uint32_t other;                     /**< where b comes from */
    tiku_nn_add_t sum;
} tiku_kits_ml_add_t;

/** @brief A softmax over the channels of each place of an image. */
typedef struct {
    tiku_kits_ml_shape_t shape;
    tiku_nn_softmax_t scale;
} tiku_kits_ml_softmax_t;

/** @brief Immutable operator metadata; dense consumes its input in flat order. */
typedef struct {
    tiku_kits_ml_layer_kind_t kind;
    union {
        tiku_kits_ml_dense_t dense;
        tiku_kits_ml_conv2d_t conv;
        tiku_kits_ml_pool2d_t pool;
        tiku_kits_ml_shape_t reshape;
        tiku_kits_ml_depthwise_t depthwise;
        tiku_kits_ml_add_t add;
        tiku_kits_ml_softmax_t softmax;
    } op;
    uint32_t input;                     /**< where its input comes from */
} tiku_kits_ml_layer_t;

/** @brief One input and one output, that of the last layer.  Every other layer's
 *         output is used by a later one. */
typedef struct {
    tiku_kits_ml_shape_t input;
    int32_t input_zero_point;
    const tiku_kits_ml_layer_t *layers;
    uint32_t count;
} tiku_kits_ml_model_t;

/** @brief Tensors a model may hold at a time, its input left out. */
#define TIKU_KITS_ML_MODEL_HELD 8U

/** @brief Return byte-aligned intermediate and operator workspace; zero is invalid. */
size_t tiku_kits_ml_model_workspace_size(const tiku_kits_ml_model_t *model);
/** @brief Return output shape, or zero fields for invalid model geometry. */
tiku_kits_ml_shape_t tiku_kits_ml_model_output_shape(const tiku_kits_ml_model_t *model);
/**
 * @brief Execute a model without allocation.
 * @note Model, parameter and input spans must remain immutable during the call.
 * @note Workspace/output are disjoint from each other and every readable span.
 * @return Dense status; failures preserve output, but workspace may change.
 */
tiku_kits_ml_dense_status_t tiku_kits_ml_model_s8(const tiku_kits_ml_model_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes);

/** @brief A model whose weighted layers are prepared, for tiku_kits_ml_model_run(). */
typedef struct {
    const tiku_kits_ml_model_t *model;
    const void *layers;                 /**< in the memory given to prepare */
    size_t layers_bytes;
    size_t output;                      /**< bytes of the model's output */
    size_t result, scratch;             /**< places in the workspace */
    size_t bytes;                       /**< of the workspace a run needs, at most
                                         *   tiku_kits_ml_model_workspace_size() */
} tiku_kits_ml_model_ready_t;

/** @brief Memory tiku_kits_ml_model_prepare() fills, in bytes; zero is invalid. */
size_t tiku_kits_ml_model_ready_size(const tiku_kits_ml_model_t *model);

/**
 * @brief Check a model's weights and scales once and prepare its layers.
 * @param ready   Set on success; it points at the model and at @p memory, which
 *                must not change, nor the model's parameters, while it is used.
 * @param memory  tiku_kits_ml_model_ready_size() bytes, aligned as an int64_t.
 * @return Dense status.  A layer that some input could overflow is not an error:
 *         it keeps its checks, and tiku_kits_ml_model_run() may report it.
 */
tiku_kits_ml_dense_status_t tiku_kits_ml_model_prepare(tiku_kits_ml_model_ready_t *ready,
    const tiku_kits_ml_model_t *model, void *memory, size_t memory_bytes);

/**
 * @brief Execute a prepared model: the outputs and the errors of
 *        tiku_kits_ml_model_s8(), in a workspace of ready->bytes.
 */
tiku_kits_ml_dense_status_t tiku_kits_ml_model_run(const tiku_kits_ml_model_ready_t *ready,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes);
#endif
