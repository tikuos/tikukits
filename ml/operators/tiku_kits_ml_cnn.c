/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_cnn.c - forwards to the kernel's convolution and pooling.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tiku_kits_ml_cnn.h"

size_t tiku_kits_ml_shape_size(tiku_kits_ml_shape_t shape)
{
    return tiku_nn_shape_size(shape);
}

tiku_kits_ml_shape_t tiku_kits_ml_conv2d_shape(const tiku_kits_ml_conv2d_t *model)
{
    return tiku_nn_conv2d_shape(model);
}

tiku_kits_ml_shape_t tiku_kits_ml_pool2d_shape(const tiku_kits_ml_pool2d_t *model)
{
    return tiku_nn_pool2d_shape(model);
}

size_t tiku_kits_ml_conv2d_scratch_size(const tiku_kits_ml_conv2d_t *model)
{
    return tiku_nn_conv2d_scratch_size(model);
}

size_t tiku_kits_ml_pool2d_scratch_size(const tiku_kits_ml_pool2d_t *model)
{
    return tiku_nn_shape_size(tiku_nn_pool2d_shape(model));
}

tiku_kits_ml_dense_status_t tiku_kits_ml_conv2d_s8(const tiku_kits_ml_conv2d_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *scratch, size_t scratch_bytes)
{
    return tiku_nn_conv2d_s8(model, input, input_bytes, output, output_capacity,
                             scratch, scratch_bytes);
}

tiku_kits_ml_dense_status_t tiku_kits_ml_pool2d_s8(const tiku_kits_ml_pool2d_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *scratch, size_t scratch_bytes)
{
    if (scratch == NULL || scratch_bytes < tiku_kits_ml_pool2d_scratch_size(model)) {
        return TIKU_KITS_ML_DENSE_ERR_SCRATCH;
    }
    return tiku_nn_pool2d_s8(model, input, input_bytes, output, output_capacity);
}
