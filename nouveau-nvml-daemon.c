#define _POSIX_C_SOURCE 200809L

#include "shared_metrics.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PGRAPH_STATUS_OFFSET    0x400700u
#define MSVLD_IDLESTATE_OFFSET  0x08404cu
#define MSVLD_HWCFG_OFFSET      0x084108u
#define MSPDEC_IDLESTATE_OFFSET 0x08504cu
#define MSPDEC_HWCFG_OFFSET     0x085108u
#define MSPPP_IDLESTATE_OFFSET  0x08604cu
#define MSPPP_HWCFG_OFFSET      0x086108u
#define BAR0_MIN_SIZE (PGRAPH_STATUS_OFFSET + 4u)
#define SAMPLE_COUNT 125u
#define SAMPLE_INTERVAL_NS 4000000L /* 4 ms -> 500 ms window */
#define MAX_PERF_LEVELS 32

static volatile sig_atomic_t running = 1;

static void handle_signal(int sig) {
    (void)sig;
    running = 0;
}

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

static bool find_nouveau_card(int *card_num_out) {
    DIR *dir = opendir("/sys/class/drm");
    if (!dir) {
        return false;
    }

    struct dirent *ent;
    int best_card = INT_MAX;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "card", 4) != 0) {
            continue;
        }
        const char *p = ent->d_name + 4;
        if (!isdigit((unsigned char)*p)) {
            continue;
        }
        char *end = NULL;
        long idx = strtol(p, &end, 10);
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
    closedir(dir);

    if (best_card == INT_MAX) {
        return false;
    }
    *card_num_out = best_card;
    return true;
}

static void resolve_device_name(int card_num, char *out, size_t out_size) {
    char path[PATH_MAX];
    char buf[64];
    snprintf(path, sizeof(path), "/sys/class/drm/card%d/device/device", card_num);
    if (read_small_file(path, buf, sizeof(buf))) {
        unsigned long dev_id = strtoul(buf, NULL, 0);
        if (dev_id == 0x0860UL || dev_id == 0x0861UL || dev_id == 0x0862UL ||
            dev_id == 0x0863UL || dev_id == 0x0864UL || dev_id == 0x0865UL ||
            dev_id == 0x0866UL || dev_id == 0x0867UL || dev_id == 0x086cUL ||
            dev_id == 0x086dUL) {
            snprintf(out, out_size, "GeForce 9300/9400 (C79)");
            return;
        }
        snprintf(out, out_size, "NVIDIA Nouveau (0x%04lx)", dev_id);
        return;
    }
    snprintf(out, out_size, "NVIDIA Nouveau GPU");
}

static bool gpu_is_runtime_active(const char *runtime_status_path) {
    char buf[64];
    if (!read_small_file(runtime_status_path, buf, sizeof(buf))) {
        return true; /* If runtime_status is absent, assume active */
    }
    return strncmp(buf, "active", 6) == 0;
}

static bool extract_mhz_field(const char *line, const char *key, uint32_t *mhz_out) {
    size_t key_len = strlen(key);
    const char *p = line;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == line || isspace((unsigned char)p[-1])) && isspace((unsigned char)p[key_len])) {
            const char *q = p + key_len;
            while (*q && isspace((unsigned char)*q)) {
                q++;
            }
            if (isdigit((unsigned char)*q)) {
                char *end = NULL;
                unsigned long val = strtoul(q, &end, 10);
                while (*end && isspace((unsigned char)*end)) {
                    end++;
                }
                if (strncmp(end, "MHz", 3) == 0) {
                    *mhz_out = (uint32_t)val;
                    return true;
                }
            }
        }
        p += key_len;
    }
    return false;
}

static int cmp_u32_desc(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    if (va < vb) return 1;
    if (va > vb) return -1;
    return 0;
}

static void parse_pstate_file(int card_num, nouveau_metrics_t *m) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/sys/kernel/debug/dri/%d/pstate", card_num);

    FILE *fp = fopen(path, "re");
    if (!fp) {
        m->pstate = 32u;
        return;
    }

    uint32_t level_cores[MAX_PERF_LEVELS];
    size_t num_levels = 0;

    bool have_active = false;
    uint32_t active_core = 0;
    uint32_t active_shader = 0;
    uint32_t active_mem = 0;
    uint32_t active_vdec = 0;

    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "AC:", 3) == 0 || strncmp(line, "DC:", 3) == 0) {
            have_active = true;
            if (extract_mhz_field(line + 3, "core", &active_core)) {
                m->core_mhz = active_core;
                m->valid_flags |= NOUVEAU_FLAG_CORE_CLK;
            }
            if (extract_mhz_field(line + 3, "shader", &active_shader)) {
                m->shader_mhz = active_shader;
                m->valid_flags |= NOUVEAU_FLAG_SHADER_CLK;
            }
            if (extract_mhz_field(line + 3, "memory", &active_mem)) {
                m->mem_mhz = active_mem;
                m->valid_flags |= NOUVEAU_FLAG_MEM_CLK;
            }
            if (extract_mhz_field(line + 3, "vdec", &active_vdec)) {
                m->video_mhz = active_vdec;
                m->valid_flags |= NOUVEAU_FLAG_VIDEO_CLK;
            }
        } else if (isxdigit((unsigned char)line[0]) && isxdigit((unsigned char)line[1]) && line[2] == ':') {
            uint32_t lvl_core = 0;
            if (extract_mhz_field(line + 3, "core", &lvl_core) && num_levels < MAX_PERF_LEVELS) {
                bool dup = false;
                for (size_t i = 0; i < num_levels; i++) {
                    if (level_cores[i] == lvl_core) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    level_cores[num_levels++] = lvl_core;
                }
            }
        }
    }
    fclose(fp);

    m->pstate = 32u; /* NVML_PSTATE_UNKNOWN */
    if (have_active && (m->valid_flags & NOUVEAU_FLAG_CORE_CLK) && num_levels > 0) {
        qsort(level_cores, num_levels, sizeof(level_cores[0]), cmp_u32_desc);
        for (size_t i = 0; i < num_levels && i <= 15u; i++) {
            if (level_cores[i] == active_core) {
                m->pstate = (uint32_t)i;
                m->valid_flags |= NOUVEAU_FLAG_PSTATE;
                break;
            }
        }
    }
}

static bool write_metrics_atomic(const nouveau_metrics_t *m) {
    int fd = open(NOUVEAU_METRICS_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }

    if (fchmod(fd, 0644) != 0) {
        close(fd);
        unlink(NOUVEAU_METRICS_TMP);
        return false;
    }

    const uint8_t *buf = (const uint8_t *)m;
    size_t remaining = sizeof(*m);
    while (remaining > 0) {
        ssize_t n = write(fd, buf, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(NOUVEAU_METRICS_TMP);
            return false;
        }
        buf += n;
        remaining -= (size_t)n;
    }

    if (close(fd) != 0) {
        unlink(NOUVEAU_METRICS_TMP);
        return false;
    }

    if (rename(NOUVEAU_METRICS_TMP, NOUVEAU_METRICS_PATH) != 0) {
        unlink(NOUVEAU_METRICS_TMP);
        return false;
    }
    return true;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int card_num = 0;
    if (!find_nouveau_card(&card_num)) {
        fprintf(stderr, "nouveau-nvml-daemon: no nouveau DRM card found\n");
        return 1;
    }

    if (mkdir(NOUVEAU_METRICS_DIR, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "nouveau-nvml-daemon: mkdir %s failed: %s\n",
                NOUVEAU_METRICS_DIR, strerror(errno));
        return 1;
    }
    chmod(NOUVEAU_METRICS_DIR, 0755);

    char resource0_path[PATH_MAX];
    snprintf(resource0_path, sizeof(resource0_path), "/sys/class/drm/card%d/device/resource0", card_num);

    int bar_fd = open(resource0_path, O_RDONLY | O_CLOEXEC);
    if (bar_fd < 0) {
        fprintf(stderr, "nouveau-nvml-daemon: open %s failed: %s\n",
                resource0_path, strerror(errno));
        return 1;
    }

    struct stat st;
    if (fstat(bar_fd, &st) != 0 || (uint64_t)st.st_size < BAR0_MIN_SIZE) {
        fprintf(stderr, "nouveau-nvml-daemon: BAR0 too small (%lld bytes)\n",
                (long long)st.st_size);
        close(bar_fd);
        return 1;
    }

    size_t map_size = (size_t)st.st_size;
    void *bar0 = mmap(NULL, map_size, PROT_READ, MAP_SHARED, bar_fd, 0);
    close(bar_fd);
    if (bar0 == MAP_FAILED) {
        fprintf(stderr, "nouveau-nvml-daemon: mmap BAR0 failed: %s\n", strerror(errno));
        return 1;
    }

    char runtime_status_path[PATH_MAX];
    snprintf(runtime_status_path, sizeof(runtime_status_path),
             "/sys/class/drm/card%d/device/power/runtime_status", card_num);

    char device_name[64];
    resolve_device_name(card_num, device_name, sizeof(device_name));

    const volatile uint32_t *pgraph_status =
        (const volatile uint32_t *)((const uint8_t *)bar0 + PGRAPH_STATUS_OFFSET);
    const volatile uint32_t *msvld_idle =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSVLD_IDLESTATE_OFFSET);
    const volatile uint32_t *mspdec_idle =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSPDEC_IDLESTATE_OFFSET);
    const volatile uint32_t *msppp_idle =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSPPP_IDLESTATE_OFFSET);
    const volatile uint32_t *msvld_hwcfg =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSVLD_HWCFG_OFFSET);
    const volatile uint32_t *mspdec_hwcfg =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSPDEC_HWCFG_OFFSET);
    const volatile uint32_t *msppp_hwcfg =
        (const volatile uint32_t *)((const uint8_t *)bar0 + MSPPP_HWCFG_OFFSET);

    bool has_vp3 = false;
    if (gpu_is_runtime_active(runtime_status_path)) {
        uint32_t c0 = *msvld_hwcfg;
        uint32_t c1 = *mspdec_hwcfg;
        uint32_t c2 = *msppp_hwcfg;
        has_vp3 = ((c0 != 0u && c0 != 0xffffffffu) ||
                   (c1 != 0u && c1 != 0xffffffffu) ||
                   (c2 != 0u && c2 != 0xffffffffu));
    }

    struct timespec sleep_req = { .tv_sec = 0, .tv_nsec = SAMPLE_INTERVAL_NS };

    while (running) {
        nouveau_metrics_t metrics;
        memset(&metrics, 0, sizeof(metrics));
        metrics.magic = NOUVEAU_METRICS_MAGIC;
        metrics.version = NOUVEAU_METRICS_VERSION;
        snprintf(metrics.device_name, sizeof(metrics.device_name), "%s", device_name);

        if (gpu_is_runtime_active(runtime_status_path)) {
            if (!has_vp3) {
                uint32_t c0 = *msvld_hwcfg;
                uint32_t c1 = *mspdec_hwcfg;
                uint32_t c2 = *msppp_hwcfg;
                has_vp3 = ((c0 != 0u && c0 != 0xffffffffu) ||
                           (c1 != 0u && c1 != 0xffffffffu) ||
                           (c2 != 0u && c2 != 0xffffffffu));
            }
            uint32_t busy = 0;
            uint32_t dec_busy = 0;
            uint32_t count = 0;
            for (uint32_t i = 0; i < SAMPLE_COUNT && running; i++) {
                uint32_t val = *pgraph_status;
                if ((val & 1u) != 0u) {
                    busy++;
                }
                if (has_vp3) {
                    uint32_t d0 = *msvld_idle;
                    uint32_t d1 = *mspdec_idle;
                    uint32_t d2 = *msppp_idle;
                    if ((d0 != 0u && d0 != 0xffffffffu) ||
                        (d1 != 0u && d1 != 0xffffffffu) ||
                        (d2 != 0u && d2 != 0xffffffffu)) {
                        dec_busy++;
                    }
                }
                count++;
                nanosleep(&sleep_req, NULL);
            }
            if (!running) {
                break;
            }
            uint32_t util = (count > 0u) ? ((busy * 100u + count / 2u) / count) : 0u;
            if (util > 100u) {
                util = 100u;
            }
            metrics.gpu_util_pct = util;
            metrics.mem_util_pct = 0u;
            metrics.valid_flags |= NOUVEAU_FLAG_UTIL;

            if (has_vp3) {
                uint32_t dutil = (count > 0u) ? ((dec_busy * 100u + count / 2u) / count) : 0u;
                if (dutil > 100u) {
                    dutil = 100u;
                }
                metrics.dec_util_pct = dutil;
                metrics.valid_flags |= NOUVEAU_FLAG_DEC_UTIL;
            }

            parse_pstate_file(card_num, &metrics);
        } else {
            metrics.gpu_util_pct = 0u;
            metrics.mem_util_pct = 0u;
            metrics.dec_util_pct = 0u;
            metrics.pstate = 32u;
            metrics.valid_flags |= NOUVEAU_FLAG_UTIL;
            if (has_vp3) {
                metrics.valid_flags |= NOUVEAU_FLAG_DEC_UTIL;
            }
            struct timespec idle_req = { .tv_sec = 0, .tv_nsec = 500000000L };
            nanosleep(&idle_req, NULL);
            if (!running) {
                break;
            }
        }

        metrics.timestamp_ns = monotonic_ns();
        write_metrics_atomic(&metrics);
    }

    unlink(NOUVEAU_METRICS_TMP);
    unlink(NOUVEAU_METRICS_PATH);
    munmap(bar0, map_size);
    return 0;
}
