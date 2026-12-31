/*
 * Tiku Operating System v0.06
 * Simple. Persistent. Intelligent.
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_ml_file.h - int8 models from a file, their weights read in place.
 *
 * ml/tools/model_import.py writes a .tkm file; ml/tools/README.md has its layout.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIKU_KITS_ML_FILE_H_
#define TIKU_KITS_ML_FILE_H_
#include "tiku_kits_ml_model.h"

/** @brief Why a file was refused. */
typedef enum {
    TIKU_KITS_ML_FILE_OK = 0,
    TIKU_KITS_ML_FILE_ERR_PARAM = -1,   /**< null, misaligned or overlapping */
    TIKU_KITS_ML_FILE_ERR_FORMAT = -2,  /**< not a model file, or one cut short */
    TIKU_KITS_ML_FILE_ERR_CRC = -3,     /**< its bytes changed since it was written */
    TIKU_KITS_ML_FILE_ERR_MEMORY = -4,  /**< too little memory for its layers */
    TIKU_KITS_ML_FILE_ERR_MODEL = -5    /**< layers that make no valid model */
} tiku_kits_ml_file_status_t;

/** @brief Memory the layers of a file take, in bytes; zero for no model file.
 *  @param file  Aligned to 4 bytes, as tiku_tfs_map() gives a file. */
size_t tiku_kits_ml_file_layers_size(const void *file, size_t bytes);

/**
 * @brief Check a model file and describe its model.
 * @param model   Set on success, for every tiku_kits_ml_model_ call.  It points
 *                at @p memory and into @p file; neither may change while in use.
 * @param memory  tiku_kits_ml_file_layers_size() bytes, aligned as a pointer.
 * @note Weights are checked by a run or by tiku_kits_ml_model_prepare().
 */
tiku_kits_ml_file_status_t tiku_kits_ml_file_open(tiku_kits_ml_model_t *model,
    const void *file, size_t bytes, void *memory, size_t memory_bytes);
#endif
