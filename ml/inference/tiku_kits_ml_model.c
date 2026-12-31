/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_model.c - mixed-layer geometry, preflight and staged execution.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tiku_kits_ml_model.h"
#include <kernel/compute/nn/tiku_nn_check.h>
#include <string.h>

/* A build with a vendor library keeps dense rows on it. */
#if TIKU_KITS_ML_CMSIS_NN || TIKU_KITS_ML_ESP_NN
#define VENDOR_DENSE 1
#else
#define VENDOR_DENSE 0
#endif

/** @brief Checked model layout and maximum intermediate/operator storage. */
typedef struct {
    tiku_kits_ml_shape_t output;
    size_t span, scratch, bytes;
} model_layout_t;

/** @brief Compare logical image shapes. */
static int same_shape(tiku_kits_ml_shape_t a, tiku_kits_ml_shape_t b)
{
    return a.height == b.height && a.width == b.width && a.channels == b.channels;
}

/** @brief Check sequential shape and zero-point connections and size the workspace. */
static model_layout_t layout(const tiku_kits_ml_model_t *model)
{
    model_layout_t none = {{0,0,0},0,0,0}, result = none;
    tiku_kits_ml_shape_t shape;
    int32_t zero;
    uint32_t i;
    uint64_t need;
    if (!tiku_nn_span(model,sizeof(*model),_Alignof(tiku_kits_ml_model_t)) ||
        !model->count || !tiku_kits_ml_shape_size(model->input) ||
        model->input_zero_point < -128 || model->input_zero_point > 127 ||
        !tiku_nn_span(model->layers,(uint64_t)model->count * sizeof(*model->layers),
                 _Alignof(tiku_kits_ml_layer_t))) { return none; }
    shape = model->input;
    zero = model->input_zero_point;
    for (i = 0; i < model->count; ++i) {
        const tiku_kits_ml_layer_t *l = &model->layers[i];
        const tiku_kits_ml_dense_t *rows = NULL;
        size_t scratch = 0, bytes = tiku_kits_ml_shape_size(shape);
        switch (l->kind) {
        case TIKU_KITS_ML_LAYER_DENSE:
            rows = &l->op.dense;
            if (rows->inputs != bytes || !rows->outputs || rows->stride < rows->inputs ||
                (rows->quant_count != 1 && rows->quant_count != rows->outputs)) { return none; }
            shape = (tiku_kits_ml_shape_t){1,1,rows->outputs};
            scratch = rows->outputs;
            break;
        case TIKU_KITS_ML_LAYER_CONV2D:
            if (!same_shape(shape,l->op.conv.input)) { return none; }
            shape = tiku_kits_ml_conv2d_shape(&l->op.conv);
            scratch = tiku_kits_ml_conv2d_scratch_size(&l->op.conv);
            rows = &l->op.conv.rows;
            if (!scratch) { return none; }
            break;
        case TIKU_KITS_ML_LAYER_DEPTHWISE:
            if (!same_shape(shape,l->op.depthwise.input)) { return none; }
            shape = tiku_nn_depthwise_shape(&l->op.depthwise);
            scratch = tiku_nn_depthwise_scratch_size(&l->op.depthwise);
            rows = &l->op.depthwise.rows;
            if (!scratch) { return none; }
            break;
        case TIKU_KITS_ML_LAYER_POOL2D:
            if (!same_shape(shape,l->op.pool.input) || zero != l->op.pool.zero_point) { return none; }
            shape = tiku_kits_ml_pool2d_shape(&l->op.pool);
            break;
        case TIKU_KITS_ML_LAYER_RESHAPE:
            shape = l->op.reshape;
            if (bytes != tiku_kits_ml_shape_size(shape)) { return none; }
            break;
        default:
            return none;
        }
        if (rows != NULL) {
            if (rows->input_zero_point != zero || rows->output_zero_point < -128 ||
                rows->output_zero_point > 127 || rows->activation_min < -128 ||
                rows->activation_max > 127 || rows->activation_min > rows->activation_max) { return none; }
            zero = rows->output_zero_point;
        }
        bytes = tiku_kits_ml_shape_size(shape);
        if (!bytes) { return none; }
        if (bytes > result.span) { result.span = bytes; }
        if (scratch > result.scratch) { result.scratch = scratch; }
    }
    need = (uint64_t)result.span * 2U + result.scratch;
    if (need > SIZE_MAX) { return none; }
    result.bytes = (size_t)need;
    result.output = shape;
    return result;
}

size_t tiku_kits_ml_model_workspace_size(const tiku_kits_ml_model_t *model)
{
    return layout(model).bytes;
}

tiku_kits_ml_shape_t tiku_kits_ml_model_output_shape(const tiku_kits_ml_model_t *model)
{
    return layout(model).output;
}

/** @brief A layer's prepared form; kept is 0 for one that runs with its checks. */
typedef struct {
    int kept;
    union {
        tiku_nn_dense_ready_t dense;
        tiku_nn_conv2d_ready_t conv;
        tiku_nn_depthwise_ready_t depthwise;
    } op;
} ready_layer_t;

/** @brief The weights and scales of a layer, or null for one without weights. */
static const tiku_kits_ml_dense_t *rows_of(const tiku_kits_ml_layer_t *l)
{
    return l->kind == TIKU_KITS_ML_LAYER_DENSE ? &l->op.dense :
           l->kind == TIKU_KITS_ML_LAYER_CONV2D ? &l->op.conv.rows :
           l->kind == TIKU_KITS_ML_LAYER_DEPTHWISE ? &l->op.depthwise.rows : NULL;
}

/** @brief Protect a model, its layers and their parameters from two write spans. */
static tiku_kits_ml_dense_status_t protect_model(const tiku_kits_ml_model_t *m,
    void *out, size_t on, void *work, size_t wn)
{
    tiku_kits_ml_dense_status_t rc = tiku_nn_protect(m,sizeof(*m),_Alignof(tiku_kits_ml_model_t),out,on,work,wn);
    uint32_t i;
    if (!rc) {
        rc = tiku_nn_protect(m->layers,(uint64_t)m->count * sizeof(*m->layers),
                             _Alignof(tiku_kits_ml_layer_t),out,on,work,wn);
    }
    for (i = 0; !rc && i < m->count; ++i) {
        const tiku_kits_ml_dense_t *rows = rows_of(&m->layers[i]);
        if (rows == NULL) { continue; }
        rc = m->layers[i].kind == TIKU_KITS_ML_LAYER_DEPTHWISE ?
             tiku_nn_protect_cells(rows,out,on,work,wn) : tiku_nn_protect_rows(rows,out,on,work,wn);
    }
    return rc;
}

/** @brief Run one layer, prepared or not; @p bytes is its input's size and then
 *         its output's. */
static tiku_kits_ml_dense_status_t run_layer(const tiku_kits_ml_layer_t *l,
    const ready_layer_t *r, const int8_t *in, size_t *bytes, int8_t *out, size_t span,
    void *scratch, size_t scratch_bytes)
{
    const size_t supplied = *bytes;
    switch (l->kind) {
    case TIKU_KITS_ML_LAYER_DENSE:
        *bytes = l->op.dense.outputs;
        return r != NULL && r->kept ? tiku_nn_dense_run(&r->op.dense,in,out) :
               tiku_kits_ml_dense_s8(&l->op.dense,in,out,scratch,scratch_bytes);
    case TIKU_KITS_ML_LAYER_CONV2D:
        if (r != NULL && r->kept) {
            *bytes = tiku_nn_shape_size(r->op.conv.output);
            return tiku_nn_conv2d_run(&r->op.conv,in,supplied,out,span,scratch,scratch_bytes);
        }
        *bytes = tiku_nn_shape_size(tiku_nn_conv2d_shape(&l->op.conv));
        return tiku_nn_conv2d_s8(&l->op.conv,in,supplied,out,span,scratch,scratch_bytes);
    case TIKU_KITS_ML_LAYER_DEPTHWISE:
        *bytes = tiku_nn_shape_size(tiku_nn_depthwise_shape(&l->op.depthwise));
        return r != NULL && r->kept ?
               tiku_nn_depthwise_run(&r->op.depthwise,in,supplied,out,span,scratch,scratch_bytes) :
               tiku_nn_depthwise_s8(&l->op.depthwise,in,supplied,out,span,scratch,scratch_bytes);
    case TIKU_KITS_ML_LAYER_POOL2D:
        *bytes = tiku_nn_shape_size(tiku_nn_pool2d_shape(&l->op.pool));
        return tiku_nn_pool2d_s8(&l->op.pool,in,supplied,out,span);
    default:
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
}

/** @brief Check the buffers of a run against its plan, then execute the layers;
 *         @p ready is null for a model that is not prepared. */
static tiku_kits_ml_dense_status_t execute(const tiku_kits_ml_model_t *model,
    const model_layout_t *plan, const tiku_kits_ml_model_ready_t *ready,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    const ready_layer_t *prepared = ready != NULL ? ready->layers : NULL;
    size_t n = tiku_nn_shape_size(plan->output), bytes = input_bytes;
    const int8_t *current = input;
    int8_t *work = workspace;
    uint32_t i;
    tiku_kits_ml_dense_status_t rc;
    if (input_bytes != tiku_nn_shape_size(model->input) || output_capacity < n) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (!workspace || workspace_bytes < plan->bytes) { return TIKU_KITS_ML_DENSE_ERR_SCRATCH; }
    if (!tiku_nn_span(output,n,1) || !tiku_nn_span(workspace,plan->bytes,1)) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (tiku_nn_overlap(output,n,workspace,plan->bytes)) { return TIKU_KITS_ML_DENSE_ERR_OVERLAP; }
    rc = tiku_nn_protect(input,input_bytes,1,output,n,workspace,plan->bytes);
    if (!rc) { rc = protect_model(model,output,n,workspace,plan->bytes); }
    if (!rc && ready != NULL) {
        rc = tiku_nn_protect(ready,sizeof(*ready),_Alignof(tiku_kits_ml_model_ready_t),output,n,workspace,plan->bytes);
        if (!rc) { rc = tiku_nn_protect(ready->layers,ready->layers_bytes,1,output,n,workspace,plan->bytes); }
    }
    if (rc) { return rc; }
    for (i = 0; i < model->count; ++i) {
        const tiku_kits_ml_layer_t *l = &model->layers[i];
        int8_t *next = current == work ? work + plan->span : work;
        if (l->kind == TIKU_KITS_ML_LAYER_RESHAPE) { continue; }
        rc = run_layer(l,prepared != NULL ? &prepared[i] : NULL,current,&bytes,next,plan->span,
                       work + 2U * plan->span,plan->scratch);
        if (rc) { return rc; }
        current = next;
    }
    memcpy(output,current,n);
    return TIKU_KITS_ML_DENSE_OK;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_model_s8(const tiku_kits_ml_model_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    model_layout_t plan = layout(model);
    return plan.bytes ? execute(model,&plan,NULL,input,input_bytes,output,output_capacity,
                                workspace,workspace_bytes) : TIKU_KITS_ML_DENSE_ERR_PARAM;
}

size_t tiku_kits_ml_model_ready_size(const tiku_kits_ml_model_t *model)
{
    uint64_t need;
    uint32_t i;
    if (!layout(model).bytes) { return 0; }
    need = (uint64_t)model->count * sizeof(ready_layer_t);
    for (i = 0; i < model->count; ++i) {
        const tiku_kits_ml_dense_t *rows = rows_of(&model->layers[i]);
        need += rows != NULL ? (uint64_t)rows->outputs * sizeof(int32_t) : 0U;
    }
    return need > SIZE_MAX ? 0 : (size_t)need;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_model_prepare(tiku_kits_ml_model_ready_t *ready,
    const tiku_kits_ml_model_t *model, void *memory, size_t memory_bytes)
{
    const size_t need = tiku_kits_ml_model_ready_size(model);
    model_layout_t plan;
    ready_layer_t *layers = memory;
    int32_t *constants;
    uint32_t i;
    tiku_kits_ml_dense_status_t rc;
    if (!need || !tiku_nn_span(ready,sizeof(*ready),_Alignof(tiku_kits_ml_model_ready_t))) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (!memory || memory_bytes < need) { return TIKU_KITS_ML_DENSE_ERR_SCRATCH; }
    if (!tiku_nn_span(memory,need,_Alignof(int64_t))) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (tiku_nn_overlap(memory,need,ready,sizeof(*ready))) { return TIKU_KITS_ML_DENSE_ERR_OVERLAP; }
    rc = protect_model(model,memory,need,ready,sizeof(*ready));
    if (rc) { return rc; }
    plan = layout(model);
    constants = (int32_t *)(void *)(layers + model->count);
    for (i = 0; i < model->count; ++i) {
        const tiku_kits_ml_layer_t *l = &model->layers[i];
        const tiku_kits_ml_dense_t *rows = rows_of(l);
        layers[i].kept = 0;
        if (rows == NULL) { continue; }
        if (l->kind == TIKU_KITS_ML_LAYER_CONV2D) {
            rc = tiku_nn_conv2d_prepare(&layers[i].op.conv,&l->op.conv,constants,rows->outputs);
        } else if (l->kind == TIKU_KITS_ML_LAYER_DEPTHWISE) {
            rc = tiku_nn_depthwise_prepare(&layers[i].op.depthwise,&l->op.depthwise,constants,rows->outputs);
        } else {
            rc = tiku_nn_dense_prepare(&layers[i].op.dense,rows,constants,rows->outputs);
        }
        if (rc && rc != TIKU_KITS_ML_DENSE_ERR_RANGE) { return rc; }
        layers[i].kept = !rc && (l->kind != TIKU_KITS_ML_LAYER_DENSE || !VENDOR_DENSE);
        constants += rows->outputs;
    }
    *ready = (tiku_kits_ml_model_ready_t){model,memory,need,plan.output,plan.span,plan.scratch,plan.bytes};
    return TIKU_KITS_ML_DENSE_OK;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_model_run(const tiku_kits_ml_model_ready_t *ready,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    model_layout_t plan;
    if (!tiku_nn_span(ready,sizeof(*ready),_Alignof(tiku_kits_ml_model_ready_t))) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    plan = (model_layout_t){ready->output,ready->span,ready->scratch,ready->bytes};
    return execute(ready->model,&plan,ready,input,input_bytes,output,output_capacity,workspace,workspace_bytes);
}
