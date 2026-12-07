#define _POSIX_C_SOURCE 200809L

#include "shared_metrics.h"

#include <ctype.h>
#include <dirent.h>
#include <drm/drm.h>
#include <drm/nouveau_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#ifndef DRM_IOCTL_NOUVEAU_GETPARAM
#define DRM_IOCTL_NOUVEAU_GETPARAM \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_NOUVEAU_GETPARAM, struct drm_nouveau_getparam)
#endif

#define STALE_THRESHOLD_NS 5000000000ULL

typedef enum nvmlReturn_enum {
    NVML_SUCCESS = 0,
    NVML_ERROR_UNINITIALIZED = 1,
    NVML_ERROR_INVALID_ARGUMENT = 2,
    NVML_ERROR_NOT_SUPPORTED = 3,
    NVML_ERROR_NO_PERMISSION = 4,
    NVML_ERROR_ALREADY_INITIALIZED = 5,
    NVML_ERROR_NOT_FOUND = 6,
    NVML_ERROR_INSUFFICIENT_SIZE = 7,
    NVML_ERROR_INSUFFICIENT_POWER = 8,
    NVML_ERROR_DRIVER_NOT_LOADED = 9,
    NVML_ERROR_TIMEOUT = 10,
    NVML_ERROR_UNKNOWN = 999
} nvmlReturn_t;

typedef struct nvmlDevice_st *nvmlDevice_t;

typedef struct nvmlMemory_st {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
} nvmlMemory_t;

typedef struct nvmlUtilization_st {
    unsigned int gpu;
    unsigned int memory;
} nvmlUtilization_t;

typedef enum nvmlTemperatureSensors_enum {
    NVML_TEMPERATURE_GPU = 0,
    NVML_TEMPERATURE_COUNT
} nvmlTemperatureSensors_t;

typedef enum nvmlTemperatureThresholds_enum {
    NVML_TEMPERATURE_THRESHOLD_SHUTDOWN = 0,
    NVML_TEMPERATURE_THRESHOLD_SLOWDOWN = 1,
    NVML_TEMPERATURE_THRESHOLD_MEM_MAX = 2,
    NVML_TEMPERATURE_THRESHOLD_GPU_MAX = 3,
    NVML_TEMPERATURE_THRESHOLD_COUNT
} nvmlTemperatureThresholds_t;

typedef enum nvmlClockType_enum {
    NVML_CLOCK_GRAPHICS = 0,
    NVML_CLOCK_SM = 1,
    NVML_CLOCK_MEM = 2,
    NVML_CLOCK_VIDEO = 3,
    NVML_CLOCK_COUNT
} nvmlClockType_t;

typedef enum nvmlPstates_enum {
    NVML_PSTATE_0 = 0,
    NVML_PSTATE_15 = 15,
    NVML_PSTATE_UNKNOWN = 32
} nvmlPstates_t;

typedef enum nvmlPcieUtilCounter_enum {
    NVML_PCIE_UTIL_TX_BYTES = 0,
    NVML_PCIE_UTIL_RX_BYTES = 1,
    NVML_PCIE_UTIL_COUNT
} nvmlPcieUtilCounter_t;

#define VALID_DEVICE_HANDLE ((nvmlDevice_t)(uintptr_t)1)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned int g_init_refcount = 0;
static int g_render_fd = -1;
static int g_card_num = -1;
static char g_hwmon_dir[PATH_MAX];
static char g_fallback_name[64] = "GeForce 9300/9400 (C79)";

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool read_small_file(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    return true;
}

static bool read_temp_millic(const char *filename, unsigned int *temp_c_out) {
    if (g_hwmon_dir[0] == '\0') {
        return false;
    }
    char path[PATH_MAX];
    char buf[64];
    int written = snprintf(path, sizeof(path), "%s/%s", g_hwmon_dir, filename);
    if (written < 0 || (size_t)written >= sizeof(path)) {
        return false;
    }
    if (!read_small_file(path, buf, sizeof(buf))) {
        return false;
    }
    errno = 0;
    long milli_c = strtol(buf, NULL, 10);
    if (errno != 0 || milli_c < 0) {
        return false;
    }
    *temp_c_out = (unsigned int)(milli_c / 1000L);
    return true;
}

static bool query_nouveau_param(uint64_t param, uint64_t *value_out) {
    if (g_render_fd < 0) {
        return false;
    }
    struct drm_nouveau_getparam req;
    memset(&req, 0, sizeof(req));
    req.param = param;
    if (ioctl(g_render_fd, DRM_IOCTL_NOUVEAU_GETPARAM, &req) != 0) {
        return false;
    }
    *value_out = req.value;
    return true;
}

static bool find_nouveau_paths(int *card_out, char *render_path_out, size_t render_sz,
                               char *hwmon_out, size_t hwmon_sz) {
    DIR *drm_dir = opendir("/sys/class/drm");
    if (!drm_dir) {
        return false;
    }

    int best_card = INT_MAX;
    struct dirent *ent;
    while ((ent = readdir(drm_dir)) != NULL) {
        if (strncmp(ent->d_name, "card", 4) != 0 || !isdigit((unsigned char)ent->d_name[4])) {
            continue;
        }
        char *end = NULL;
        long idx = strtol(ent->d_name + 4, &end, 10);
        if (*end != '\0' || idx < 0 || idx > 255) {
            continue;
        }

        char driver_link[PATH_MAX];
        char target[PATH_MAX];
        snprintf(driver_link, sizeof(driver_link), "/sys/class/drm/card%ld/device/driver", idx);
        ssize_t len = readlink(driver_link, target, sizeof(target) - 1);
        if (len <= 0) {
            continue;
        }
        target[len] = '\0';
        const char *base = strrchr(target, '/');
        base = base ? base + 1 : target;
        if (strcmp(base, "nouveau") == 0 && (int)idx < best_card) {
            best_card = (int)idx;
        }
    }
    closedir(drm_dir);

    if (best_card == INT_MAX) {
        return false;
    }
    *card_out = best_card;

    /* Find matching renderD* node */
    snprintf(render_path_out, render_sz, "/dev/dri/renderD128");
    char dev_drm_dir[PATH_MAX];
    snprintf(dev_drm_dir, sizeof(dev_drm_dir), "/sys/class/drm/card%d/device/drm", best_card);
    DIR *dd = opendir(dev_drm_dir);
    if (dd) {
        while ((ent = readdir(dd)) != NULL) {
            if (strncmp(ent->d_name, "renderD", 7) == 0) {
                snprintf(render_path_out, render_sz, "/dev/dri/%s", ent->d_name);
                break;
            }
        }
        closedir(dd);
    }

    /* Find matching hwmon* directory */
    hwmon_out[0] = '\0';
    char hwmon_parent[128];
    snprintf(hwmon_parent, sizeof(hwmon_parent), "/sys/class/drm/card%d/device/hwmon", best_card);
    DIR *hd = opendir(hwmon_parent);
    if (hd) {
        while ((ent = readdir(hd)) != NULL) {
            if (strncmp(ent->d_name, "hwmon", 5) == 0) {
                int w = snprintf(hwmon_out, hwmon_sz, "%s/%s", hwmon_parent, ent->d_name);
                if (w < 0 || (size_t)w >= hwmon_sz) {
                    hwmon_out[0] = '\0';
                }
                break;
            }
        }
        closedir(hd);
    }

    return true;
}

static bool read_fresh_snapshot(nouveau_metrics_t *snap_out) {
    int fd = open(NOUVEAU_METRICS_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    nouveau_metrics_t tmp;
    uint8_t *dst = (uint8_t *)&tmp;
    size_t remaining = sizeof(tmp);
    while (remaining > 0) {
        ssize_t n = read(fd, dst, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        if (n == 0) {
            close(fd);
            return false;
        }
        dst += n;
        remaining -= (size_t)n;
    }
    close(fd);

    if (tmp.magic != NOUVEAU_METRICS_MAGIC || tmp.version != NOUVEAU_METRICS_VERSION) {
        return false;
    }

    uint64_t now = monotonic_ns();
    if (now == 0 || tmp.timestamp_ns > now || (now - tmp.timestamp_ns) > STALE_THRESHOLD_NS) {
        return false;
    }

    *snap_out = tmp;
    return true;
}

static nvmlReturn_t check_ready_device(nvmlDevice_t device) {
    if (g_init_refcount == 0 || g_render_fd < 0) {
        return NVML_ERROR_UNINITIALIZED;
    }
    if (device != VALID_DEVICE_HANDLE) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlInit_v2(void) {
    pthread_mutex_lock(&g_lock);
    if (g_init_refcount > 0) {
        g_init_refcount++;
        pthread_mutex_unlock(&g_lock);
        return NVML_SUCCESS;
    }

    char render_path[PATH_MAX];
    char hwmon_path[PATH_MAX];
    int card_num = -1;
    if (!find_nouveau_paths(&card_num, render_path, sizeof(render_path), hwmon_path, sizeof(hwmon_path))) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_DRIVER_NOT_LOADED;
    }

    int fd = open(render_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        /* Fallback to card node if render node cannot be opened */
        snprintf(render_path, sizeof(render_path), "/dev/dri/card%d", card_num);
        fd = open(render_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            pthread_mutex_unlock(&g_lock);
            return NVML_ERROR_NO_PERMISSION;
        }
    }

    g_render_fd = fd;
    uint64_t fb_size = 0;
    if (!query_nouveau_param(NOUVEAU_GETPARAM_FB_SIZE, &fb_size)) {
        close(g_render_fd);
        g_render_fd = -1;
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_DRIVER_NOT_LOADED;
    }

    g_card_num = card_num;
    snprintf(g_hwmon_dir, sizeof(g_hwmon_dir), "%s", hwmon_path);

    char dev_id_path[PATH_MAX];
    char dev_id_buf[64];
    snprintf(dev_id_path, sizeof(dev_id_path), "/sys/class/drm/card%d/device/device", g_card_num);
    if (read_small_file(dev_id_path, dev_id_buf, sizeof(dev_id_buf))) {
        unsigned long dev_id = strtoul(dev_id_buf, NULL, 0);
        if (dev_id >= 0x0860UL && dev_id <= 0x086fUL) {
            snprintf(g_fallback_name, sizeof(g_fallback_name), "GeForce 9300/9400 (C79)");
        } else {
            snprintf(g_fallback_name, sizeof(g_fallback_name), "NVIDIA Nouveau (0x%04lx)", dev_id);
        }
    }

    g_init_refcount = 1;
    pthread_mutex_unlock(&g_lock);
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlInit(void) {
    return nvmlInit_v2();
}

nvmlReturn_t nvmlShutdown(void) {
    pthread_mutex_lock(&g_lock);
    if (g_init_refcount == 0) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_UNINITIALIZED;
    }
    g_init_refcount--;
    if (g_init_refcount == 0) {
        if (g_render_fd >= 0) {
            close(g_render_fd);
            g_render_fd = -1;
        }
        g_card_num = -1;
        g_hwmon_dir[0] = '\0';
    }
    pthread_mutex_unlock(&g_lock);
    return NVML_SUCCESS;
}

const char *nvmlErrorString(nvmlReturn_t result) {
    switch (result) {
        case NVML_SUCCESS: return "Success";
        case NVML_ERROR_UNINITIALIZED: return "Uninitialized";
        case NVML_ERROR_INVALID_ARGUMENT: return "Invalid Argument";
        case NVML_ERROR_NOT_SUPPORTED: return "Not Supported";
        case NVML_ERROR_NO_PERMISSION: return "Insufficient Permissions";
        case NVML_ERROR_ALREADY_INITIALIZED: return "Already Initialized";
        case NVML_ERROR_NOT_FOUND: return "Not Found";
        case NVML_ERROR_INSUFFICIENT_SIZE: return "Insufficient Size";
        case NVML_ERROR_INSUFFICIENT_POWER: return "Insufficient Power";
        case NVML_ERROR_DRIVER_NOT_LOADED: return "Driver Not Loaded";
        case NVML_ERROR_TIMEOUT: return "Timeout";
        default: return "Unknown Error";
    }
}

nvmlReturn_t nvmlDeviceGetCount_v2(unsigned int *deviceCount) {
    if (!deviceCount) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    if (g_init_refcount == 0) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_UNINITIALIZED;
    }
    *deviceCount = 1u;
    pthread_mutex_unlock(&g_lock);
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetCount(unsigned int *deviceCount) {
    return nvmlDeviceGetCount_v2(deviceCount);
}

nvmlReturn_t nvmlDeviceGetHandleByIndex_v2(unsigned int index, nvmlDevice_t *device) {
    if (!device) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    if (g_init_refcount == 0) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_UNINITIALIZED;
    }
    if (index != 0u) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    *device = VALID_DEVICE_HANDLE;
    pthread_mutex_unlock(&g_lock);
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device) {
    return nvmlDeviceGetHandleByIndex_v2(index, device);
}

nvmlReturn_t nvmlDeviceGetName(nvmlDevice_t device, char *name, unsigned int length) {
    if (!name || length == 0u) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    if (rc != NVML_SUCCESS) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }

    nouveau_metrics_t snap;
    if (read_fresh_snapshot(&snap) && snap.device_name[0] != '\0') {
        snprintf(name, length, "%s", snap.device_name);
    } else {
        snprintf(name, length, "%s", g_fallback_name);
    }
    pthread_mutex_unlock(&g_lock);
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetUtilizationRates(nvmlDevice_t device, nvmlUtilization_t *utilization) {
    if (!utilization) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    if (rc != NVML_SUCCESS) {
        return rc;
    }

    nouveau_metrics_t snap;
    if (!read_fresh_snapshot(&snap) || !(snap.valid_flags & NOUVEAU_FLAG_UTIL)) {
        return NVML_ERROR_NOT_SUPPORTED;
    }

    utilization->gpu = snap.gpu_util_pct;
    utilization->memory = snap.mem_util_pct;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory) {
    if (!memory) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    if (rc != NVML_SUCCESS) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }

    uint64_t total = 0;
    uint64_t used = 0;
    bool ok_total = query_nouveau_param(NOUVEAU_GETPARAM_FB_SIZE, &total);
    bool ok_used = query_nouveau_param(NOUVEAU_GETPARAM_VRAM_USED, &used);
    pthread_mutex_unlock(&g_lock);

    if (!ok_total || !ok_used) {
        return NVML_ERROR_NOT_SUPPORTED;
    }

    memory->total = (unsigned long long)total;
    memory->used = (unsigned long long)used;
    memory->free = (total > used) ? (unsigned long long)(total - used) : 0ULL;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetTemperature(nvmlDevice_t device, nvmlTemperatureSensors_t sensorType,
                                      unsigned int *temp) {
    if (!temp) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    if (rc != NVML_SUCCESS) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }
    if (sensorType != NVML_TEMPERATURE_GPU) {
        pthread_mutex_unlock(&g_lock);
        return NVML_ERROR_NOT_SUPPORTED;
    }

    bool ok = read_temp_millic("temp1_input", temp);
    pthread_mutex_unlock(&g_lock);
    return ok ? NVML_SUCCESS : NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetTemperatureThreshold(nvmlDevice_t device,
                                               nvmlTemperatureThresholds_t thresholdType,
                                               unsigned int *temp) {
    if (!temp) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    if (rc != NVML_SUCCESS) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }

    bool ok = false;
    switch (thresholdType) {
        case NVML_TEMPERATURE_THRESHOLD_SHUTDOWN:
            ok = read_temp_millic("temp1_emergency", temp) || read_temp_millic("temp1_crit", temp);
            break;
        case NVML_TEMPERATURE_THRESHOLD_SLOWDOWN:
        case NVML_TEMPERATURE_THRESHOLD_GPU_MAX:
            ok = read_temp_millic("temp1_max", temp) || read_temp_millic("temp1_crit", temp);
            break;
        case NVML_TEMPERATURE_THRESHOLD_MEM_MAX:
        default:
            ok = false;
            break;
    }
    pthread_mutex_unlock(&g_lock);
    return ok ? NVML_SUCCESS : NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetClockInfo(nvmlDevice_t device, nvmlClockType_t type, unsigned int *clock) {
    if (!clock) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    if (rc != NVML_SUCCESS) {
        return rc;
    }

    nouveau_metrics_t snap;
    if (!read_fresh_snapshot(&snap)) {
        return NVML_ERROR_NOT_SUPPORTED;
    }

    switch (type) {
        case NVML_CLOCK_GRAPHICS:
            if (snap.valid_flags & NOUVEAU_FLAG_CORE_CLK) {
                *clock = snap.core_mhz;
                return NVML_SUCCESS;
            }
            break;
        case NVML_CLOCK_SM:
            if (snap.valid_flags & NOUVEAU_FLAG_SHADER_CLK) {
                *clock = snap.shader_mhz;
                return NVML_SUCCESS;
            }
            break;
        case NVML_CLOCK_MEM:
            if (snap.valid_flags & NOUVEAU_FLAG_MEM_CLK) {
                *clock = snap.mem_mhz;
                return NVML_SUCCESS;
            }
            break;
        case NVML_CLOCK_VIDEO:
            if (snap.valid_flags & NOUVEAU_FLAG_VIDEO_CLK) {
                *clock = snap.video_mhz;
                return NVML_SUCCESS;
            }
            break;
        default:
            break;
    }
    return NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetPowerState(nvmlDevice_t device, nvmlPstates_t *pState) {
    if (!pState) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    if (rc != NVML_SUCCESS) {
        return rc;
    }

    nouveau_metrics_t snap;
    if (!read_fresh_snapshot(&snap) || !(snap.valid_flags & NOUVEAU_FLAG_PSTATE)) {
        return NVML_ERROR_NOT_SUPPORTED;
    }
    *pState = (nvmlPstates_t)snap.pstate;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetPowerUsage(nvmlDevice_t device, unsigned int *power) {
    if (!power) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    return (rc != NVML_SUCCESS) ? rc : NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetPowerManagementLimit(nvmlDevice_t device, unsigned int *limit) {
    if (!limit) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    return (rc != NVML_SUCCESS) ? rc : NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetPcieThroughput(nvmlDevice_t device, nvmlPcieUtilCounter_t counter,
                                         unsigned int *value) {
    (void)counter;
    if (!value) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    return (rc != NVML_SUCCESS) ? rc : NVML_ERROR_NOT_SUPPORTED;
}

nvmlReturn_t nvmlDeviceGetDecoderUtilization(nvmlDevice_t device, unsigned int *utilization,
                                             unsigned int *samplingPeriodUs) {
    if (!utilization || !samplingPeriodUs) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    if (rc != NVML_SUCCESS) {
        return rc;
    }

    nouveau_metrics_t snap;
    if (!read_fresh_snapshot(&snap) || !(snap.valid_flags & NOUVEAU_FLAG_DEC_UTIL)) {
        return NVML_ERROR_NOT_SUPPORTED;
    }

    *utilization = snap.dec_util_pct;
    *samplingPeriodUs = 500000u;
    return NVML_SUCCESS;
}

/*
 * The C79 has no hardware video encoder. btop only draws the DEC meter when
 * the encoder query also succeeds, so report a constant 0% (encoder never busy).
 */
nvmlReturn_t nvmlDeviceGetEncoderUtilization(nvmlDevice_t device, unsigned int *utilization,
                                             unsigned int *samplingPeriodUs) {
    if (!utilization || !samplingPeriodUs) {
        return NVML_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&g_lock);
    nvmlReturn_t rc = check_ready_device(device);
    pthread_mutex_unlock(&g_lock);
    if (rc != NVML_SUCCESS) {
        return rc;
    }
    *utilization = 0u;
    *samplingPeriodUs = 500000u;
    return NVML_SUCCESS;
}
