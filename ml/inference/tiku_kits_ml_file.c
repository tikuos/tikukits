/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_file.c - layer descriptors from the words of a model file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tiku_kits_ml_file.h"
#include <kernel/compute/nn/tiku_nn_check.h>
#include <kernel/memory/tiku_nvm_mirror.h>

/* The file is little-endian words, as every target is: a head, a record of the
 * same size for each layer, then weights, biases and scales. */
enum { MAGIC, BYTES, SUM, COUNT, IMAGE, ZERO = IMAGE + 3, HEAD };
enum { KIND, INPUT, SHAPE, WINDOW = SHAPE + 3, REST = WINDOW + 10, RECORD = REST + 13 };
#define TKM1 0x314D4B54UL

/** @brief The number of layers of a file with a head and all its records, or 0. */
static uint32_t layers_in(const uint32_t *w, size_t bytes)
{
    if (!tiku_nn_span(w, bytes, sizeof(uint32_t)) || bytes < (HEAD + RECORD) * 4U ||
        w[MAGIC] != TKM1 || w[BYTES] != bytes ||
        w[COUNT] > (bytes / 4U - HEAD) / RECORD) {
        return 0;
    }
    return w[COUNT];
}

static tiku_nn_shape_t shape_at(const uint32_t *w)
{
    return (tiku_nn_shape_t){w[0], w[1], w[2]};
}

/** @brief The @p n bytes at place @p at of a file, after its records, or null. */
static const void *data(const uint32_t *w, uint32_t at, uint64_t n, uint32_t align)
{
    const uint32_t from = (HEAD + w[COUNT] * RECORD) * 4U;
    return at < from || at > w[BYTES] || n > w[BYTES] - at || at % align ? NULL :
           (const uint8_t *)w + at;
}

/** @brief The weights and the scales of a layer; @p r is the rest of its record.
 *  @return 0 when they are not in the file. */
static int weights(tiku_kits_ml_dense_t *d, const uint32_t *w, const uint32_t *r, int cells)
{
    *d = (tiku_kits_ml_dense_t){
        .inputs = r[0], .outputs = r[1], .stride = cells ? r[1] : r[0], .quant_count = r[2],
        .weights = data(w, r[3], (uint64_t)r[0] * r[1], 1),
        .bias = r[4] ? data(w, r[4], (uint64_t)r[1] * 4U, 4) : NULL,
        .multiplier = data(w, r[5], (uint64_t)r[2] * 4U, 4),
        .shift = data(w, r[6], r[2], 1),
        .input_zero_point = (int32_t)r[7], .output_zero_point = (int32_t)r[8],
        .activation_min = (int32_t)r[9], .activation_max = (int32_t)r[10]
    };
    return d->weights && d->multiplier && d->shift && (!r[4] || d->bias);
}

/** @brief Fill layer @p i of a file.  @return 0 for a record it may not hold. */
static int fill(tiku_kits_ml_layer_t *l, const uint32_t *w, uint32_t i)
{
    /* The words of the rest that a layer of each kind has. */
    static const uint8_t used[] = {11, 11, 4, 0, 11, 13, 2};
    const uint32_t *v = w + HEAD + i * RECORD, *r = v + REST, *p = v + WINDOW;
    const uint32_t kind = v[KIND];
    const int window = kind == TIKU_KITS_ML_LAYER_CONV2D || kind == TIKU_KITS_ML_LAYER_POOL2D ||
                       kind == TIKU_KITS_ML_LAYER_DEPTHWISE;
    const tiku_nn_window_t s = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9]};
    uint32_t k, set = 0;
    if (kind >= sizeof(used)) {
        return 0;
    }
    /* A word that a layer does not use is zero. */
    for (k = kind == TIKU_KITS_ML_LAYER_DENSE ? SHAPE : WINDOW; k < WINDOW; k++) { set |= v[k]; }
    for (k = window ? REST : WINDOW; k < REST; k++) { set |= v[k]; }
    for (k = REST + used[kind]; k < RECORD; k++) { set |= v[k]; }
    if (set) {
        return 0;
    }
    l->kind = (tiku_kits_ml_layer_kind_t)kind;
    l->input = v[INPUT];
    switch (l->kind) {
    case TIKU_KITS_ML_LAYER_DENSE:
        return weights(&l->op.dense, w, r, 0);
    case TIKU_KITS_ML_LAYER_CONV2D:
        l->op.conv.input = shape_at(v + SHAPE);
        l->op.conv.window = s;
        return weights(&l->op.conv.rows, w, r, 0);
    case TIKU_KITS_ML_LAYER_DEPTHWISE:
        l->op.depthwise.input = shape_at(v + SHAPE);
        l->op.depthwise.window = s;
        return weights(&l->op.depthwise.rows, w, r, 1);
    case TIKU_KITS_ML_LAYER_POOL2D:
        l->op.pool = (tiku_kits_ml_pool2d_t){shape_at(v + SHAPE), s,
            r[0] ? TIKU_KITS_ML_POOL_AVERAGE : TIKU_KITS_ML_POOL_MAX,
            (int32_t)r[1], (int32_t)r[2], (int32_t)r[3]};
        return r[0] <= 1U;
    case TIKU_KITS_ML_LAYER_RESHAPE:
        l->op.reshape = shape_at(v + SHAPE);
        return 1;
    case TIKU_KITS_ML_LAYER_ADD:
        l->op.add = (tiku_kits_ml_add_t){shape_at(v + SHAPE), r[0], {
            {(int32_t)r[1], (int32_t)r[2], (int32_t)r[3]},
            {(int32_t)r[4], (int32_t)r[5], (int32_t)r[6]},
            (int32_t)r[7], (int32_t)r[8], (int32_t)r[9], (int32_t)r[10],
            (int32_t)r[11], (int32_t)r[12]}};
        return 1;
    default:
        l->op.softmax = (tiku_kits_ml_softmax_t){shape_at(v + SHAPE), {(int32_t)r[0], (int32_t)r[1]}};
        return 1;
    }
}

size_t tiku_kits_ml_file_layers_size(const void *file, size_t bytes)
{
    const uint64_t need = (uint64_t)layers_in(file, bytes) * sizeof(tiku_kits_ml_layer_t);
    return need > SIZE_MAX ? 0 : (size_t)need;
}

tiku_kits_ml_file_status_t tiku_kits_ml_file_open(tiku_kits_ml_model_t *model,
    const void *file, size_t bytes, void *memory, size_t memory_bytes)
{
    const uint32_t *w = file;
    const size_t need = tiku_kits_ml_file_layers_size(file, bytes);
    tiku_kits_ml_layer_t *layers = memory;
    tiku_kits_ml_model_t m;
    uint32_t i;
    if (!tiku_nn_span(model, sizeof(*model), _Alignof(tiku_kits_ml_model_t)) ||
        !tiku_nn_span(file, bytes, sizeof(uint32_t))) {
        return TIKU_KITS_ML_FILE_ERR_PARAM;
    }
    if (!need) {
        return TIKU_KITS_ML_FILE_ERR_FORMAT;
    }
    if (memory_bytes < need) {
        return TIKU_KITS_ML_FILE_ERR_MEMORY;
    }
    if (!tiku_nn_span(memory, need, _Alignof(tiku_kits_ml_layer_t)) ||
        tiku_nn_overlap(memory, need, file, bytes) ||
        tiku_nn_overlap(memory, need, model, sizeof(*model)) ||
        tiku_nn_overlap(file, bytes, model, sizeof(*model))) {
        return TIKU_KITS_ML_FILE_ERR_PARAM;
    }
    if (tiku_nvm_crc32(w + COUNT, bytes - COUNT * 4U) != w[SUM]) {
        return TIKU_KITS_ML_FILE_ERR_CRC;
    }
    for (i = 0; i < w[COUNT]; i++) {
        if (!fill(&layers[i], w, i)) {
            return TIKU_KITS_ML_FILE_ERR_MODEL;
        }
    }
    m = (tiku_kits_ml_model_t){shape_at(w + IMAGE), (int32_t)w[ZERO], layers, w[COUNT]};
    if (!tiku_kits_ml_model_workspace_size(&m)) {    /* shapes, scales, and which layer reads which */
        return TIKU_KITS_ML_FILE_ERR_MODEL;
    }
    *model = m;
    return TIKU_KITS_ML_FILE_OK;
}
