/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_model.c - model geometry, tensor placement and execution.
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

/* A tensor is a number: 0 is the model's input and n + 1 the output of layer n.
 * A reshape's output is its input under another shape, and takes no place. */

/** @brief The tensor that layer @p i takes from @p where; above @p i for one that
 *         is not earlier. */
static uint32_t taken(uint32_t i, uint32_t where)
{
    return where == 0 ? i : where == TIKU_KITS_ML_INPUT ? 0 : where;
}

/** @brief The tensor whose bytes @p t has: past the reshapes. */
static uint32_t held(const tiku_kits_ml_model_t *m, uint32_t t)
{
    while (t != 0 && m->layers[t - 1U].kind == TIKU_KITS_ML_LAYER_RESHAPE) {
        t = taken(t - 1U, m->layers[t - 1U].input);
    }
    return t;
}

/** @brief The shape of tensor @p t, zero fields when its layer is invalid. */
static tiku_nn_shape_t shape_of(const tiku_kits_ml_model_t *m, uint32_t t)
{
    const tiku_nn_shape_t none = {0, 0, 0};
    const tiku_kits_ml_layer_t *l;
    if (t == 0) {
        return m->input;
    }
    l = &m->layers[t - 1U];
    switch (l->kind) {
    case TIKU_KITS_ML_LAYER_DENSE:
        return (tiku_nn_shape_t){1, 1, l->op.dense.outputs};
    case TIKU_KITS_ML_LAYER_CONV2D:
        return tiku_nn_conv2d_shape(&l->op.conv);
    case TIKU_KITS_ML_LAYER_DEPTHWISE:
        return tiku_nn_depthwise_shape(&l->op.depthwise);
    case TIKU_KITS_ML_LAYER_POOL2D:
        return tiku_nn_pool2d_shape(&l->op.pool);
    case TIKU_KITS_ML_LAYER_RESHAPE:
        return l->op.reshape;
    case TIKU_KITS_ML_LAYER_ADD:
        return l->op.add.shape;
    case TIKU_KITS_ML_LAYER_SOFTMAX:
        return l->op.softmax.shape;
    default:
        return none;
    }
}

/** @brief The weights and scales of a layer, or null for one without weights. */
static const tiku_kits_ml_dense_t *rows_of(const tiku_kits_ml_layer_t *l)
{
    return l->kind == TIKU_KITS_ML_LAYER_DENSE ? &l->op.dense :
           l->kind == TIKU_KITS_ML_LAYER_CONV2D ? &l->op.conv.rows :
           l->kind == TIKU_KITS_ML_LAYER_DEPTHWISE ? &l->op.depthwise.rows : NULL;
}

/** @brief The zero point of tensor @p t. */
static int32_t zero_of(const tiku_kits_ml_model_t *m, uint32_t t)
{
    const tiku_kits_ml_layer_t *l;
    t = held(m, t);
    if (t == 0) {
        return m->input_zero_point;
    }
    l = &m->layers[t - 1U];
    return l->kind == TIKU_KITS_ML_LAYER_POOL2D ? l->op.pool.zero_point :
           l->kind == TIKU_KITS_ML_LAYER_ADD ? l->op.add.sum.output_zero_point :
           l->kind == TIKU_KITS_ML_LAYER_SOFTMAX ? INT8_MIN :
           rows_of(l)->output_zero_point;
}

/** @brief Whether tensor @p t, an earlier one than layer @p i, has a shape. */
static int fits(const tiku_kits_ml_model_t *m, uint32_t i, uint32_t t,
                tiku_nn_shape_t shape)
{
    tiku_nn_shape_t s;
    if (t > i) {
        return 0;
    }
    s = shape_of(m, t);
    return s.height == shape.height && s.width == shape.width &&
           s.channels == shape.channels;
}

/** @brief Check layer @p i against the tensors it takes; its earlier layers are
 *         valid.  @return 1 and the operator's scratch, or 0. */
static int joined(const tiku_kits_ml_model_t *m, uint32_t i, size_t *scratch)
{
    const tiku_kits_ml_layer_t *l = &m->layers[i];
    const tiku_kits_ml_dense_t *rows = rows_of(l);
    const uint32_t in = taken(i, l->input);
    uint32_t other;
    *scratch = 0;
    if (in > i) {
        return 0;
    }
    switch (l->kind) {
    case TIKU_KITS_ML_LAYER_DENSE:
        if (rows->inputs != tiku_nn_shape_size(shape_of(m, in)) || !rows->outputs ||
            rows->stride < rows->inputs ||
            (rows->quant_count != 1 && rows->quant_count != rows->outputs)) {
            return 0;
        }
        *scratch = rows->outputs;
        break;
    case TIKU_KITS_ML_LAYER_CONV2D:
        *scratch = tiku_nn_conv2d_scratch_size(&l->op.conv);
        if (!*scratch || !fits(m, i, in, l->op.conv.input)) {
            return 0;
        }
        break;
    case TIKU_KITS_ML_LAYER_DEPTHWISE:
        *scratch = tiku_nn_depthwise_scratch_size(&l->op.depthwise);
        if (!*scratch || !fits(m, i, in, l->op.depthwise.input)) {
            return 0;
        }
        break;
    case TIKU_KITS_ML_LAYER_POOL2D:
        if (!fits(m, i, in, l->op.pool.input) ||
            zero_of(m, in) != l->op.pool.zero_point) {
            return 0;
        }
        break;
    case TIKU_KITS_ML_LAYER_RESHAPE:
        if (tiku_nn_shape_size(shape_of(m, in)) != tiku_nn_shape_size(l->op.reshape)) {
            return 0;
        }
        break;
    case TIKU_KITS_ML_LAYER_ADD:
        other = taken(i, l->op.add.other);
        if (!fits(m, i, in, l->op.add.shape) || !fits(m, i, other, l->op.add.shape) ||
            !tiku_nn_add_valid(&l->op.add.sum) ||
            zero_of(m, in) != l->op.add.sum.a.zero_point ||
            zero_of(m, other) != l->op.add.sum.b.zero_point) {
            return 0;
        }
        break;
    case TIKU_KITS_ML_LAYER_SOFTMAX:
        if (!fits(m, i, in, l->op.softmax.shape) ||
            l->op.softmax.shape.channels > TIKU_NN_SOFTMAX_DEPTH ||
            !tiku_nn_softmax_valid(&l->op.softmax.scale)) {
            return 0;
        }
        break;
    default:
        return 0;
    }
    if (rows != NULL && (rows->input_zero_point != zero_of(m, in) ||
        rows->output_zero_point < -128 || rows->output_zero_point > 127 ||
        rows->activation_min < -128 || rows->activation_max > 127 ||
        rows->activation_min > rows->activation_max)) {
        return 0;
    }
    return tiku_nn_shape_size(shape_of(m, i + 1U)) != 0;
}

/** @brief The last layer that reads the bytes of tensor @p t: the layer count for
 *         the model's output, or 0 for a tensor nothing reads. */
static uint32_t last_use(const tiku_kits_ml_model_t *m, uint32_t t)
{
    uint32_t i = m->count;
    if (held(m, m->count) == t) {
        return m->count;
    }
    while (i-- > t) {
        const tiku_kits_ml_layer_t *l = &m->layers[i];
        if (l->kind != TIKU_KITS_ML_LAYER_RESHAPE &&
            (held(m, taken(i, l->input)) == t ||
             (l->kind == TIKU_KITS_ML_LAYER_ADD &&
              held(m, taken(i, l->op.add.other)) == t))) {
            return i;
        }
    }
    return 0;
}

/** @brief The places of tensors in the workspace: what each holds, until which
 *         layer, and the most bytes it had to hold so far. */
typedef struct {
    uint32_t count;
    uint32_t tensor[TIKU_KITS_ML_MODEL_HELD], last[TIKU_KITS_ML_MODEL_HELD];
    size_t size[TIKU_KITS_ML_MODEL_HELD];
} places_t;

/** @brief The place of tensor @p t. */
static uint32_t place_of(const places_t *p, uint32_t t)
{
    uint32_t k = 0;
    while (p->tensor[k] != t) {
        ++k;
    }
    return k;
}

/** @brief Whether @p size suits @p bytes better than @p than: the smallest that is
 *         enough, or else the largest. */
static int suits(size_t size, size_t than, size_t bytes)
{
    return than < bytes ? size > than : size >= bytes && size < than;
}

/** @brief Give the output of layer @p i, @p bytes long, a place: for a sum and a
 *         softmax that of an operand read here for the last time, else the free one
 *         that suits it best, else a new one.
 *  @return TIKU_KITS_ML_MODEL_HELD without one. */
static uint32_t put(const tiku_kits_ml_model_t *m, uint32_t i, size_t bytes,
                    places_t *p)
{
    const tiku_kits_ml_layer_t *l = &m->layers[i];
    const int sum = l->kind == TIKU_KITS_ML_LAYER_ADD;
    const int over = sum || l->kind == TIKU_KITS_ML_LAYER_SOFTMAX;
    const uint32_t in = held(m, taken(i, l->input));
    const uint32_t other = sum ? held(m, taken(i, l->op.add.other)) : in;
    uint32_t best = TIKU_KITS_ML_MODEL_HELD, k;
    for (k = 0; k < p->count; ++k) {
        if (over && p->last[k] == i && (p->tensor[k] == in || p->tensor[k] == other)) {
            best = k;                   /* computed in place */
            break;
        }
        if (p->last[k] < i && (best == TIKU_KITS_ML_MODEL_HELD ||
                               suits(p->size[k], p->size[best], bytes))) {
            best = k;
        }
    }
    if (best == TIKU_KITS_ML_MODEL_HELD) {
        if (p->count == TIKU_KITS_ML_MODEL_HELD) {
            return best;
        }
        best = p->count++;
        p->size[best] = 0;
    }
    p->tensor[best] = i + 1U;
    p->last[best] = last_use(m, i + 1U);
    p->size[best] = p->size[best] < bytes ? bytes : p->size[best];
    return best;
}

/** @brief The workspace of a model: a place for each held tensor, the scratch and
 *         the whole. */
typedef struct {
    size_t place[TIKU_KITS_ML_MODEL_HELD];
    size_t scratch, bytes;
} plan_t;

/** @brief Check a model and lay out its workspace; 0 bytes when it is invalid. */
static plan_t layout(const tiku_kits_ml_model_t *m)
{
    const plan_t none = {{0}, 0, 0};
    plan_t plan = none;
    places_t places = {0};
    uint64_t need = 0;
    size_t most = 0, scratch;
    uint32_t i;
    if (!tiku_nn_span(m, sizeof(*m), _Alignof(tiku_kits_ml_model_t)) || !m->count ||
        m->count == UINT32_MAX || !tiku_nn_shape_size(m->input) ||
        m->input_zero_point < -128 || m->input_zero_point > 127 ||
        !tiku_nn_span(m->layers, (uint64_t)m->count * sizeof(*m->layers),
                      _Alignof(tiku_kits_ml_layer_t))) {
        return none;
    }
    for (i = 0; i < m->count; ++i) {
        if (!joined(m, i, &scratch)) {
            return none;
        }
        most = scratch > most ? scratch : most;
    }
    for (i = 0; i < m->count; ++i) {
        if (m->layers[i].kind == TIKU_KITS_ML_LAYER_RESHAPE) {
            continue;
        }
        if (!last_use(m, i + 1U) ||
            put(m, i, tiku_nn_shape_size(shape_of(m, i + 1U)), &places) ==
            TIKU_KITS_ML_MODEL_HELD) {
            return none;
        }
    }
    for (i = 0; i < places.count; ++i) {
        plan.place[i] = (size_t)need;
        need += places.size[i];
        if (need > SIZE_MAX) {
            return none;
        }
    }
    plan.scratch = (size_t)need;
    need += most;
    if (need > SIZE_MAX) {
        return none;
    }
    /* A model of reshapes alone holds nothing, and one byte says it is valid. */
    plan.bytes = need != 0 ? (size_t)need : 1U;
    return plan;
}

size_t tiku_kits_ml_model_workspace_size(const tiku_kits_ml_model_t *model)
{
    return layout(model).bytes;
}

tiku_kits_ml_shape_t tiku_kits_ml_model_output_shape(const tiku_kits_ml_model_t *model)
{
    const tiku_kits_ml_shape_t none = {0, 0, 0};
    return layout(model).bytes ? shape_of(model, model->count) : none;
}

/** @brief The place of the model's input, which is not in the workspace. */
#define OUTSIDE SIZE_MAX

/** @brief A layer's prepared form, kept 0 for one that runs with its checks, and
 *         the places of its tensors in the workspace. */
typedef struct {
    size_t in, other, out;
    int kept;
    union {
        tiku_nn_dense_ready_t dense;
        tiku_nn_conv2d_ready_t conv;
        tiku_nn_depthwise_ready_t depthwise;
    } op;
} ready_layer_t;

/** @brief The place of tensor @p t in the workspace. */
static size_t locate(const tiku_kits_ml_model_t *m, const plan_t *plan,
                     const places_t *places, uint32_t t)
{
    t = held(m, t);
    return t == 0 ? OUTSIDE : plan->place[place_of(places, t)];
}

/** @brief Find the tensors of layer @p i, no reshape, and place its output. */
static void arrange(const tiku_kits_ml_model_t *m, const plan_t *plan,
                    places_t *places, uint32_t i, ready_layer_t *r)
{
    const tiku_kits_ml_layer_t *l = &m->layers[i];
    r->in = locate(m, plan, places, taken(i, l->input));
    r->other = l->kind == TIKU_KITS_ML_LAYER_ADD ?
               locate(m, plan, places, taken(i, l->op.add.other)) : OUTSIDE;
    r->out = plan->place[put(m, i, tiku_nn_shape_size(shape_of(m, i + 1U)), places)];
}

/** @brief The scratch a prepared layer gathers its windows in, when one window
 *         does not take more. */
#define WINDOWS_BYTES 8192U

/** @brief The scratch of @p width windows of @p one byte each, or of those that fit
 *         WINDOWS_BYTES and the @p most the layer takes unprepared, at least one. */
static size_t windows(size_t one, uint32_t width, size_t most)
{
    size_t n = most < WINDOWS_BYTES ? most : WINDOWS_BYTES;
    n = one != 0 ? n / one : 0;
    n = n < width ? n : width;
    return n > 1U ? n * one : one;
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

/** @brief Run layer @p l, prepared or not, in the @p n bytes of a workspace whose
 *         scratch begins at @p scratch. */
static tiku_kits_ml_dense_status_t run_layer(const tiku_kits_ml_layer_t *l,
    const ready_layer_t *r, const int8_t *input, int8_t *work, size_t scratch, size_t n)
{
    const int8_t *in = r->in == OUTSIDE ? input : work + r->in;
    int8_t *out = work + r->out;
    void *spare = work + scratch;
    const size_t room = n - r->out, left = n - scratch;
    switch (l->kind) {
    case TIKU_KITS_ML_LAYER_DENSE:
        return r->kept ? tiku_nn_dense_run(&r->op.dense,in,out) :
               tiku_kits_ml_dense_s8(&l->op.dense,in,out,spare,left);
    case TIKU_KITS_ML_LAYER_CONV2D:
        return r->kept ?
            tiku_nn_conv2d_run(&r->op.conv,in,tiku_nn_shape_size(l->op.conv.input),out,room,spare,left) :
            tiku_nn_conv2d_s8(&l->op.conv,in,tiku_nn_shape_size(l->op.conv.input),out,room,spare,left);
    case TIKU_KITS_ML_LAYER_DEPTHWISE:
        return r->kept ?
            tiku_nn_depthwise_run(&r->op.depthwise,in,tiku_nn_shape_size(l->op.depthwise.input),out,room,spare,left) :
            tiku_nn_depthwise_s8(&l->op.depthwise,in,tiku_nn_shape_size(l->op.depthwise.input),out,room,spare,left);
    case TIKU_KITS_ML_LAYER_POOL2D:
        return tiku_nn_pool2d_s8(&l->op.pool,in,tiku_nn_shape_size(l->op.pool.input),out,room);
    case TIKU_KITS_ML_LAYER_ADD:
        return tiku_nn_add_s8(&l->op.add.sum,in,r->other == OUTSIDE ? input : work + r->other,out,
                              tiku_nn_shape_size(l->op.add.shape));
    case TIKU_KITS_ML_LAYER_SOFTMAX:
        return tiku_nn_softmax_s8(&l->op.softmax.scale,in,out,
                                  (size_t)l->op.softmax.shape.height * l->op.softmax.shape.width,
                                  l->op.softmax.shape.channels);
    default:
        return TIKU_KITS_ML_DENSE_ERR_PARAM;
    }
}

/** @brief Check the buffers of a run and execute the layers.  @p ready is null for
 *         a model that is not prepared, whose workspace @p plan has. */
static tiku_kits_ml_dense_status_t execute(const tiku_kits_ml_model_t *model,
    const plan_t *plan, const tiku_kits_ml_model_ready_t *ready, size_t n,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    const ready_layer_t *prepared = ready != NULL ? ready->layers : NULL;
    const size_t need = ready != NULL ? ready->bytes : plan->bytes;
    const size_t scratch = ready != NULL ? ready->scratch : plan->scratch;
    int8_t *work = workspace;
    places_t places = {0};
    size_t result;
    uint32_t i;
    tiku_kits_ml_dense_status_t rc;
    if (input_bytes != tiku_nn_shape_size(model->input) || output_capacity < n) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (!workspace || workspace_bytes < need) { return TIKU_KITS_ML_DENSE_ERR_SCRATCH; }
    if (!tiku_nn_span(output,n,1) || !tiku_nn_span(workspace,need,1)) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    if (tiku_nn_overlap(output,n,workspace,need)) { return TIKU_KITS_ML_DENSE_ERR_OVERLAP; }
    rc = tiku_nn_protect(input,input_bytes,1,output,n,workspace,need);
    if (!rc) { rc = protect_model(model,output,n,workspace,need); }
    if (!rc && ready != NULL) {
        rc = tiku_nn_protect(ready,sizeof(*ready),_Alignof(tiku_kits_ml_model_ready_t),output,n,workspace,need);
        if (!rc) { rc = tiku_nn_protect(ready->layers,ready->layers_bytes,1,output,n,workspace,need); }
    }
    if (rc) { return rc; }
    for (i = 0; i < model->count; ++i) {
        ready_layer_t here;
        if (model->layers[i].kind == TIKU_KITS_ML_LAYER_RESHAPE) { continue; }
        if (prepared == NULL) {
            here.kept = 0;
            arrange(model,plan,&places,i,&here);
        }
        rc = run_layer(&model->layers[i],prepared != NULL ? &prepared[i] : &here,input,work,scratch,need);
        if (rc) { return rc; }
    }
    result = ready != NULL ? ready->result : locate(model,plan,&places,model->count);
    memcpy(output,result == OUTSIDE ? input : work + result,n);
    return TIKU_KITS_ML_DENSE_OK;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_model_s8(const tiku_kits_ml_model_t *model,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    const plan_t plan = layout(model);
    return plan.bytes ? execute(model,&plan,NULL,tiku_nn_shape_size(shape_of(model,model->count)),
                                input,input_bytes,output,output_capacity,workspace,workspace_bytes) :
                        TIKU_KITS_ML_DENSE_ERR_PARAM;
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
    ready_layer_t *layers = memory;
    places_t places = {0};
    plan_t plan;
    int32_t *constants;
    size_t scratch, most = 0;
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
        if (l->kind == TIKU_KITS_ML_LAYER_RESHAPE) { continue; }
        arrange(model,&plan,&places,i,&layers[i]);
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
        (void)joined(model,i,&scratch);
        if (layers[i].kept) {
            scratch = l->kind == TIKU_KITS_ML_LAYER_CONV2D ?
                windows(tiku_nn_conv2d_run_scratch_size(&layers[i].op.conv),layers[i].op.conv.output.width,scratch) :
                l->kind == TIKU_KITS_ML_LAYER_DEPTHWISE ?
                windows(tiku_nn_depthwise_run_scratch_size(&layers[i].op.depthwise),layers[i].op.depthwise.output.width,scratch) : 0;
        }
        most = scratch > most ? scratch : most;
    }
    *ready = (tiku_kits_ml_model_ready_t){
        .model = model, .layers = memory, .layers_bytes = need,
        .output = tiku_nn_shape_size(shape_of(model,model->count)),
        .result = locate(model,&plan,&places,model->count),
        .scratch = plan.scratch, .bytes = plan.scratch + most != 0 ? plan.scratch + most : 1U
    };
    return TIKU_KITS_ML_DENSE_OK;
}

tiku_kits_ml_dense_status_t tiku_kits_ml_model_run(const tiku_kits_ml_model_ready_t *ready,
    const int8_t *input, size_t input_bytes, int8_t *output, size_t output_capacity,
    void *workspace, size_t workspace_bytes)
{
    if (!tiku_nn_span(ready,sizeof(*ready),_Alignof(tiku_kits_ml_model_ready_t))) { return TIKU_KITS_ML_DENSE_ERR_PARAM; }
    return execute(ready->model,NULL,ready,ready->output,input,input_bytes,output,output_capacity,workspace,workspace_bytes);
}
