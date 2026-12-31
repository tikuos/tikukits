/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_cnn.h - the kernel's convolution and pooling under the kit's names.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIKU_KITS_ML_CNN_H_
#define TIKU_KITS_ML_CNN_H_
#include <kernel/compute/nn/tiku_nn_conv.h>
#include <kernel/compute/nn/tiku_nn_depthwise.h>
#include "tiku_kits_ml_dense.h"

typedef tiku_nn_shape_t tiku_kits_ml_shape_t;
typedef tiku_nn_window_t tiku_kits_ml_window_t;
typedef tiku_nn_conv2d_t tiku_kits_ml_conv2d_t;
typedef tiku_nn_depthwise_t tiku_kits_ml_depthwise_t;
typedef tiku_nn_pool_kind_t tiku_kits_ml_pool_kind_t;
typedef tiku_nn_pool2d_t tiku_kits_ml_pool2d_t;
#define TIKU_KITS_ML_POOL_MAX     TIKU_NN_POOL_MAX
#define TIKU_KITS_ML_POOL_AVERAGE TIKU_NN_POOL_AVERAGE

/* Each is the tiku_nn_ call of the same name. */
size_t tiku_kits_ml_shape_size(tiku_kits_ml_shape_t shape);
tiku_kits_ml_shape_t tiku_kits_ml_conv2d_shape(const tiku_kits_ml_conv2d_t *model);
tiku_kits_ml_shape_t tiku_kits_ml_pool2d_shape(const tiku_kits_ml_pool2d_t *model);
size_t tiku_kits_ml_conv2d_scratch_size(const tiku_kits_ml_conv2d_t *model);
size_t tiku_kits_ml_pool2d_scratch_size(const tiku_kits_ml_pool2d_t *model);
tiku_kits_ml_dense_status_t tiku_kits_ml_conv2d_s8(const tiku_kits_ml_conv2d_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *scratch, size_t scratch_bytes);
/* The kernel's pooling needs no scratch.  This name still asks for the bytes the
 * query above gives, and does not write to them. */
tiku_kits_ml_dense_status_t tiku_kits_ml_pool2d_s8(const tiku_kits_ml_pool2d_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *scratch, size_t scratch_bytes);
#endif
