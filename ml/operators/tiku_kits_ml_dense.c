/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_dense.c - the kernel's dense layer, with the optional vendor rows.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tiku_kits_ml_dense.h"
#include "tiku_kits_ml_dense_backend.h"
#include <string.h>

size_t tiku_kits_ml_dense_scratch_size(const tiku_kits_ml_dense_t *model)
{
    return tiku_nn_dense_scratch_size(model);
}

#if TIKU_KITS_ML_CMSIS_NN || TIKU_KITS_ML_ESP_NN
#if TIKU_KITS_ML_ESP_NN
#define VENDOR_ROW tiku_kits_ml_esp_row
#else
#define VENDOR_ROW tiku_kits_ml_cmsis_row
#endif
/** @brief Compute row @p r with the vendor library; 0 when it does not take
 *         the row, an invalid one included.  Its accumulators are int32, so the
 *         largest sum the weights can make has to fit. */
static int vendor_row(const tiku_kits_ml_dense_t *m, uint32_t r,
                      const int8_t *input, int8_t *output)
{
    const int8_t *weights = m->weights + (size_t)r * m->stride;
    const uint32_t q = m->quant_count == 1 ? 0 : r;
    const int32_t bias = m->bias != NULL ? m->bias[r] : 0;
    int64_t zero = m->input_zero_point < 0 ? -m->input_zero_point :
                   m->input_zero_point;
    int64_t largest = bias < 0 ? -(int64_t)bias : bias;
    int64_t limit = INT32_MAX - 128;
    int64_t sum = 0;
    uint32_t i;
    if (m->multiplier[q] < 0 || m->shift[q] < -31 || m->shift[q] > 30) {
        return 0;
    }
    for (i = 0; i < m->inputs; ++i) {
        if (weights[i] == INT8_MIN) {
            return 0;
        }
        sum += weights[i];
        largest += (weights[i] < 0 ? -weights[i] : weights[i]) * (128 + zero);
    }
    if (m->shift[q] > 0) {
        limit >>= m->shift[q];
    }
    return largest <= limit && VENDOR_ROW(m, weights, input, bias, sum, q, output);
}

tiku_kits_ml_dense_status_t tiku_kits_ml_dense_s8(
    const tiku_kits_ml_dense_t *model, const int8_t *input, int8_t *output,
    void *scratch, size_t scratch_bytes)
{
    int8_t *staged = scratch;
    uint32_t r;
    tiku_nn_status_t status = tiku_nn_dense_check(model, input, output, scratch,
                                                  scratch_bytes);
    for (r = 0; status == TIKU_NN_OK && r < model->outputs; ++r) {
        if (!vendor_row(model, r, input, &staged[r])) {
            /* A row the library does not take is a layer of one output. */
            const uint32_t q = model->quant_count == 1 ? 0 : r;
            tiku_nn_dense_t one = *model;
            int8_t spare;
            one.outputs = one.quant_count = 1;
            one.weights += (size_t)r * one.stride;
            one.bias = one.bias != NULL ? one.bias + r : NULL;
            one.multiplier += q;
            one.shift += q;
            status = tiku_nn_dense_s8(&one, input, &staged[r], &spare, 1);
        }
    }
    if (status == TIKU_NN_OK) {
        memcpy(output, staged, model->outputs);
    }
    return status;
}
#else
tiku_kits_ml_dense_status_t tiku_kits_ml_dense_s8(
    const tiku_kits_ml_dense_t *model, const int8_t *input, int8_t *output,
    void *scratch, size_t scratch_bytes)
{
    return tiku_nn_dense_s8(model, input, output, scratch, scratch_bytes);
}
#endif
