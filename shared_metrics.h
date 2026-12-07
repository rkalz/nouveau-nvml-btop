#ifndef NOUVEAU_NVML_SHARED_METRICS_H
#define NOUVEAU_NVML_SHARED_METRICS_H

#include <stdint.h>

#define NOUVEAU_METRICS_DIR "/run/nouveau-nvml"
#define NOUVEAU_METRICS_PATH "/run/nouveau-nvml/metrics.bin"
#define NOUVEAU_METRICS_TMP "/run/nouveau-nvml/metrics.tmp"

#define NOUVEAU_METRICS_MAGIC 0x4E564D4C55493031ULL
#define NOUVEAU_METRICS_VERSION 2u

#define NOUVEAU_FLAG_UTIL       (1u << 0)
#define NOUVEAU_FLAG_CORE_CLK   (1u << 1)
#define NOUVEAU_FLAG_SHADER_CLK (1u << 2)
#define NOUVEAU_FLAG_MEM_CLK    (1u << 3)
#define NOUVEAU_FLAG_VIDEO_CLK  (1u << 4)
#define NOUVEAU_FLAG_PSTATE     (1u << 5)
#define NOUVEAU_FLAG_DEC_UTIL   (1u << 6)

typedef struct nouveau_metrics {
    uint64_t magic;
    uint32_t version;
    uint32_t valid_flags;
    uint64_t timestamp_ns;
    uint32_t gpu_util_pct;
    uint32_t mem_util_pct;
    uint32_t core_mhz;
    uint32_t shader_mhz;
    uint32_t mem_mhz;
    uint32_t video_mhz;
    uint32_t pstate;
    uint32_t dec_util_pct;
    char device_name[64];
} nouveau_metrics_t;

#endif /* NOUVEAU_NVML_SHARED_METRICS_H */
