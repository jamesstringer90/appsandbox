#pragma once
#define ASB_FILE_BATCH_MAX 128
#define ASB_GRID_MAX_PANES 32
#define ASB_NOT_IMPLEMENTED 120
#define ASB_MIC_CHUNK_BASE64 64000
#define ASB_MIC_CHUNK_BYTES (ASB_MIC_CHUNK_BASE64 / 4 * 3)
const char *asb_api_operations_json(void);
