/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_dense.h - the kernel's int8 dense layer under the kit's names.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIKU_KITS_ML_DENSE_H_
#define TIKU_KITS_ML_DENSE_H_
#include <kernel/compute/nn/tiku_nn_dense.h>

typedef tiku_nn_status_t tiku_kits_ml_dense_status_t;
typedef tiku_nn_dense_t tiku_kits_ml_dense_t;
#define TIKU_KITS_ML_DENSE_OK          TIKU_NN_OK
#define TIKU_KITS_ML_DENSE_ERR_PARAM   TIKU_NN_ERR_PARAM
#define TIKU_KITS_ML_DENSE_ERR_RANGE   TIKU_NN_ERR_RANGE
#define TIKU_KITS_ML_DENSE_ERR_OVERLAP TIKU_NN_ERR_OVERLAP
#define TIKU_KITS_ML_DENSE_ERR_SCRATCH TIKU_NN_ERR_SCRATCH

/** @brief tiku_nn_dense_scratch_size(). */
size_t tiku_kits_ml_dense_scratch_size(const tiku_kits_ml_dense_t *model);

/** @brief tiku_nn_dense_s8(), or a vendor library for the rows it takes in a
 *         build that selects one; the outputs and the errors are the same. */
tiku_kits_ml_dense_status_t tiku_kits_ml_dense_s8(
    const tiku_kits_ml_dense_t *model, const int8_t *input, int8_t *output,
    void *scratch, size_t scratch_bytes);
#endif
