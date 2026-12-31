/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_dense.c - validated dense inference with staged publication.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tiku_kits_ml_dense.h"
#include "tiku_kits_ml_dense_backend.h"
#include <kernel/compute/tiku_compute_row.h>
#include <string.h>

/* Inlined at -Os too, where the calls take longer than the tests in them. */
#define CHECK_INLINE static inline __attribute__((always_inline))

/** @brief Check readable or writable span representation and natural alignment;
 *         the alignment is a power of two. */
CHECK_INLINE int valid_span(const void *ptr, uint64_t bytes, uintptr_t alignment)
{
    uintptr_t base = (uintptr_t)ptr;
    return ptr != NULL && (base & (alignment - 1U)) == 0 && bytes <= SIZE_MAX &&
           bytes <= UINTPTR_MAX - base;
}

/** @brief Test overlap of validated spans. */
CHECK_INLINE int overlaps(const void *a, uint64_t an, const void *b, uint64_t bn)
{
    uintptr_t ap = (uintptr_t)a, bp = (uintptr_t)b;
    return ap < bp + (uintptr_t)bn && bp < ap + (uintptr_t)an;
}

/** @brief Check a readable span and its disjointness from writable buffers. */
static tiku_kits_ml_dense_status_t readable(const void *ptr, uint64_t bytes,
    uintptr_t align, int8_t *out, uint32_t n, void *scratch)
{
    if (!valid_span(ptr, bytes, align)) {
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
    if (overlaps(ptr, bytes, out, n) || overlaps(ptr, bytes, scratch, n)) {
        return TIKU_KITS_ML_DENSE_ERR_OVERLAP;
    }
    return TIKU_KITS_ML_DENSE_OK;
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
#endif

/** @brief What stopped the service at row @p r: its scale or a weight of -128,
 *         else a sum that does not fit an int32_t. */
static tiku_kits_ml_dense_status_t refused(const tiku_kits_ml_dense_t *m, uint32_t r)
{
    const uint32_t q = m->quant_count == 1 ? 0 : r;
    const int8_t *weights = m->weights + (size_t)r * m->stride;
    uint32_t i;
    if (tiku_compute_layer_largest(m->multiplier[q], m->shift[q]) < 0) {
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
    for (i = 0; i < m->inputs; ++i) {
        if (weights[i] == INT8_MIN) {
            return TIKU_KITS_ML_DENSE_ERR_PARAM;
        }
    }
    return TIKU_KITS_ML_DENSE_ERR_RANGE;
}

size_t tiku_kits_ml_dense_scratch_size(const tiku_kits_ml_dense_t *model)
{
    if (!valid_span(model, sizeof(*model), _Alignof(tiku_kits_ml_dense_t))) {
        return 0;
    }
#if SIZE_MAX < UINT32_MAX
    if (model->outputs > SIZE_MAX) {
        return 0;
    }
#endif
    return (size_t)model->outputs;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_dense_s8(
    const tiku_kits_ml_dense_t *model, const int8_t *input, int8_t *output,
    void *scratch, size_t scratch_bytes)
{
    tiku_kits_ml_dense_t m;
    tiku_kits_ml_dense_status_t status;
    uint64_t weight_bytes;
    tiku_compute_layer_s8_t layer;
    uint32_t r;
    uint32_t end;
    int run;
    int8_t *staged = scratch;
    if (!valid_span(model, sizeof(*model), _Alignof(tiku_kits_ml_dense_t))) {
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
    m = *model;
    if (m.inputs == 0 || m.outputs == 0 || m.stride < m.inputs ||
        (m.quant_count != 1 && m.quant_count != m.outputs) ||
        m.input_zero_point < -128 || m.input_zero_point > 127 ||
        m.output_zero_point < -128 || m.output_zero_point > 127 ||
        m.activation_min < -128 || m.activation_max > 127 ||
        m.activation_min > m.activation_max) {
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
    if (scratch == NULL || (uint64_t)scratch_bytes < m.outputs) {
        return TIKU_KITS_ML_DENSE_ERR_SCRATCH;
    }
    if (!valid_span(output, m.outputs, 1) || !valid_span(scratch, m.outputs, 1)) {
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
    if (overlaps(output, m.outputs, scratch, m.outputs)) {
        return TIKU_KITS_ML_DENSE_ERR_OVERLAP;
    }
    weight_bytes = (uint64_t)(m.outputs - 1U) * m.stride + m.inputs;
#define CHECK_READ(ptr, bytes, alignment) do { \
    status = readable(ptr, bytes, alignment, output, m.outputs, scratch); \
    if (status != TIKU_KITS_ML_DENSE_OK) { return status; } \
} while (0)
    CHECK_READ(model, sizeof(*model), _Alignof(tiku_kits_ml_dense_t));
    CHECK_READ(input, m.inputs, 1);
    CHECK_READ(m.weights, weight_bytes, 1);
    CHECK_READ(m.multiplier, (uint64_t)m.quant_count * sizeof(int32_t), _Alignof(int32_t));
    CHECK_READ(m.shift, m.quant_count, 1);
    if (m.bias != NULL) {
        CHECK_READ(m.bias, (uint64_t)m.outputs * sizeof(int32_t), _Alignof(int32_t));
    }
#undef CHECK_READ
    layer = (tiku_compute_layer_s8_t){
        .weights = m.weights, .stride = m.stride, .inputs = m.inputs,
        .bias = m.bias, .input_offset = -m.input_zero_point,
        .multiplier = m.multiplier, .shift = m.shift, .each = m.quant_count != 1,
        .output_offset = m.output_zero_point,
        .min = m.activation_min, .max = m.activation_max
    };
    run = tiku_compute_rows_begin();
    for (r = 0; r < m.outputs; r = end) {
        end = m.outputs;
#if TIKU_KITS_ML_CMSIS_NN || TIKU_KITS_ML_ESP_NN
        end = r + 1;
        if (vendor_row(&m, r, input, &staged[r])) {
            continue;
        }
#endif
        r = tiku_compute_layer_s8(run, &layer, input, staged, r, end);
        if (r != end) {
            return refused(&m, r);
        }
    }
    memcpy(output, staged, m.outputs);
    return TIKU_KITS_ML_DENSE_OK;
}
