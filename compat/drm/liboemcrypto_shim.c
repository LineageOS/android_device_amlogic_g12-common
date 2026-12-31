/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 */

/*
 * Installed as liboemcrypto.so and linked against liboemcrypto_vendor.so via
 * DT_NEEDED so dlsym() intercepts only _oecc48, _oecc1501, and _oecc93 while
 * all other symbols resolve directly from liboemcrypto_vendor.so (preserving
 * exact symbol presence/absence for both pre-v16 and v16+ libraries).
 *
 * With OEMCRYPTO_V16, _oecc105 is intercepted too. libwvhidl.so uses that one
 * if it exists, so it must not be exported in front of a pre-v16 library.
 */

#define LOG_TAG "oemcrypto_shim"

#include <dlfcn.h>
#include <errno.h>
#include <linux/types.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <log/log.h>

#define VENDOR_OEMCRYPTO_PATH "/vendor/lib/liboemcrypto_vendor.so"

#define SECURE_HEAP_DEFAULT_VERSION             1
#define SECURE_HEAP_USER_TA_VERSION             3

struct secure_block_info {
    __u32 version;
    __u32 size;
    __u32 handle;
    __u32 unused;
    __u32 state;
    __u32 id_high;
    __u32 id_low;
    __u32 paddr;
    __u32 psize;
    __u64 handle_extend;
    __u64 paddr_extend;
};

/*
 * Shared between liboemcrypto_shim and libsecmem_shim: length of the codec header (CSD)
 * in front of a frame, in an unused part of the secure_block_info page.
 */
#define CSD_LEN_OFFSET 0x800

typedef struct {
    int version;
    int numFds;
    int numInts;
    int data[1];
} shim_native_handle_t;

/* 32-bit OEMCrypto_DestBufferDesc */
typedef struct {
    uint32_t type;
    void *handle_or_addr;
    uint32_t max_length;
    uint32_t offset;
} shim_dest_buffer_desc_t;

#define OEMCrypto_BufferType_Secure 1
#define OEMCrypto_WholeSample 3 /* first and last subsample */

static void *g_vendor_lib = NULL;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
/* Pre-v16 vendor OEMCrypto wants secmem handles, v16 resolves dmabuf fds itself. */
static int g_translate_fd = 0;

static void init_vendor_lib(void) {
    g_vendor_lib = dlopen("liboemcrypto_vendor.so", RTLD_NOLOAD | RTLD_NOW);
    if (!g_vendor_lib) {
        g_vendor_lib = dlopen(VENDOR_OEMCRYPTO_PATH, RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_vendor_lib) {
        ALOGE("Failed to dlopen %s: %s", VENDOR_OEMCRYPTO_PATH, dlerror());
    } else {
        g_translate_fd = dlsym(g_vendor_lib, "_oecc105") == NULL;
        ALOGI("Loaded vendor OEMCrypto from %s (fd translation %s)", VENDOR_OEMCRYPTO_PATH,
              g_translate_fd ? "on" : "off");
    }
}

static void *resolve_sym(const char *name) {
    pthread_once(&g_once, init_vendor_lib);
    if (!g_vendor_lib) return NULL;
    void *fn = dlsym(g_vendor_lib, name);
    if (!fn) {
        ALOGE("Failed to dlsym %s: %s", name, dlerror());
    }
    return fn;
}

/* OEMCrypto_CopyBuffer */
typedef uint32_t (*fn_oecc93_t)(uint32_t session, const void *data_addr, uint32_t data_len,
                                const shim_dest_buffer_desc_t *out_buffer,
                                uint32_t subsample_flags);

/*
 * H.264/HEVC parameter sets that only come in the codec header (CSD) never reach the
 * decoder: libmediahal_videodec expects libsecmem to put them in front of the frames, but
 * the legacy TA can't. Keep the CSD here, where it is in the clear, and write it in front
 * of every frame of the same decoder (secure pool).
 */
#define CSD_MAX_SIZE 1024
#define CSD_SLOTS 8

static pthread_mutex_t g_csd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct csd {
    uint32_t pool;
    uint32_t len;
    uint8_t data[CSD_MAX_SIZE];
} g_csd[CSD_SLOTS];

/* Finds H.264/HEVC parameter sets, from the SPS or VPS up to the first other NAL unit. */
static uint32_t find_csd(const uint8_t *d, uint32_t len, uint32_t *start) {
    int found = 0, hevc = 0;
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (d[i] || d[i + 1] || d[i + 2] != 1) continue;
        uint8_t nal = d[i + 3], type = nal & 0x1f;
        if (!found) {
            hevc = nal == 0x40;
            found = hevc || type == 7;
            *start = i && !d[i - 1] ? i - 1 : i;
        } else if (hevc ? nal != 0x42 && nal != 0x44 : type != 8 && type != 13 && type != 15) {
            return i - *start;
        }
    }
    return found ? len - *start : 0;
}

/*
 * Whether d only has H.264 PPS NAL units and belongs to an H.264 CSD. Checking the stored
 * CSD matters, as e.g. an HEVC IDR slice looks like an H.264 PPS.
 */
static int is_h264_pps(const struct csd *csd, const uint8_t *d, uint32_t len) {
    if (csd->len < 5 || (csd->data[csd->data[2] == 1 ? 3 : 4] & 0x1f) != 7) return 0;
    for (uint32_t i = 0; i + 3 < len; i++) {
        if (!d[i] && !d[i + 1] && d[i + 2] == 1 && (d[i + 3] & 0x1f) != 8) return 0;
    }
    return 1;
}

/* clear is the data to be written, or NULL if it is encrypted. */
static void handle_csd(uint32_t session, const uint8_t *clear, uint32_t len,
                       const struct secure_block_info *block, uint32_t *csd_len,
                       shim_dest_buffer_desc_t *desc) {
    /* With v16 the kernel renews handles, so use the thread ID it looks up the pool with. */
    uint32_t pool = g_translate_fd ? block->handle >> 8 : block->id_low;
    struct csd *csd = &g_csd[pool % CSD_SLOTS];

    if (desc->offset == 0) {
        *csd_len = 0;
        /* Only H.264 and HEVC frames start with a start code. */
        if (!clear || len < 5 || clear[0] || clear[1] || clear[2] || clear[3] != 1) return;

        uint32_t start, found = find_csd(clear, len, &start);
        pthread_mutex_lock(&g_csd_lock);
        if (found) {
            /* On its own, or in front of a frame when the format changes. */
            csd->pool = pool;
            csd->len = found <= CSD_MAX_SIZE ? found : 0;
            memcpy(csd->data, clear + start, csd->len);
        } else if (csd->pool == pool && is_h264_pps(csd, clear, len)) {
            /* MediaCodec sends csd-0 (SPS) and csd-1 (PPS) on their own: keep both. */
            if (csd->len < len || memcmp(csd->data + csd->len - len, clear, len)) {
                if (len <= CSD_MAX_SIZE - csd->len) {
                    memcpy(csd->data + csd->len, clear, len);
                    csd->len += len;
                }
            }
        } else if (csd->pool == pool && csd->len && desc->max_length + csd->len <= block->size) {
            fn_oecc93_t copy_fn = (fn_oecc93_t)resolve_sym("_oecc93");
            shim_dest_buffer_desc_t dst = *desc;
            dst.max_length += csd->len;
            if (copy_fn && !copy_fn(session, csd->data, csd->len, &dst, OEMCrypto_WholeSample))
                *csd_len = csd->len;
        }
        pthread_mutex_unlock(&g_csd_lock);
    }
    desc->offset += *csd_len;
    desc->max_length += *csd_len;
}

static const shim_dest_buffer_desc_t *prepare_dest_buffer(
        uint32_t session, const void *clear, uint32_t len,
        const shim_dest_buffer_desc_t *in_desc,
        shim_dest_buffer_desc_t *local_desc,
        shim_native_handle_t *local_nh) {
    pthread_once(&g_once, init_vendor_lib);
    if (!in_desc || in_desc->type != OEMCrypto_BufferType_Secure ||
        !in_desc->handle_or_addr) {
        return in_desc;
    }

    const shim_native_handle_t *nh = (const shim_native_handle_t *)in_desc->handle_or_addr;
    uint32_t raw_val = (uint32_t)nh->data[0];

    /* Already a secmem handle (0xe2e0XXXX) or paddr, not an fd. */
    if ((raw_val >> 16) != 0 || nh->numFds <= 0) {
        return in_desc;
    }

    int dmabuf_fd = nh->data[0];
    size_t map_len = CSD_LEN_OFFSET + sizeof(uint32_t);
    struct secure_block_info *block = (struct secure_block_info *)mmap(
            NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, dmabuf_fd, 0);
    if (block == MAP_FAILED) {
        ALOGE("prepare_dest_buffer: mmap(fd=%d) failed: %s", dmabuf_fd, strerror(errno));
        return in_desc;
    }

    uint32_t ver = block->version;
    uint32_t sec_handle = block->handle;
    uint32_t vdec_handle = block->unused;
    uint32_t paddr = block->paddr;

    /*
     * v16 maps the fd again to get the address, on every call. Mapping it here before that
     * only restores the handle that the kernel replaced with the previous address.
     */
    if (!g_translate_fd) {
        *local_desc = *in_desc;
        if (ver == SECURE_HEAP_USER_TA_VERSION) {
            handle_csd(session, clear, len, block,
                       (uint32_t *)((uint8_t *)block + CSD_LEN_OFFSET), local_desc);
        }
        munmap(block, map_len);
        return local_desc;
    }

    uint32_t target_handle = 0;
    if (ver == SECURE_HEAP_USER_TA_VERSION) {
        /* Prefer recycled mSecmemSession handle stored by libsecmem_shim. */
        if ((vdec_handle >> 20) == 0xe2e) {
            target_handle = vdec_handle;
        } else if (sec_handle != 0) {
            target_handle = sec_handle;
        }
    } else if (paddr != 0) {
        target_handle = paddr;
    } else if (sec_handle != 0) {
        target_handle = sec_handle;
    }

    if (target_handle == 0) {
        ALOGE("prepare_dest_buffer: fd=%d has empty secure_block_info (ver=%u, handle=0x%x, paddr=0x%x)",
              dmabuf_fd, ver, sec_handle, paddr);
        munmap(block, map_len);
        return in_desc;
    }

    *local_nh = *nh;
    local_nh->data[0] = (int)target_handle;

    *local_desc = *in_desc;
    local_desc->handle_or_addr = local_nh;

    if (ver == SECURE_HEAP_USER_TA_VERSION) {
        handle_csd(session, clear, len, block,
                   (uint32_t *)((uint8_t *)block + CSD_LEN_OFFSET), local_desc);
    }
    munmap(block, map_len);
    return local_desc;
}

/* OEMCrypto_DecryptCENC */
typedef uint32_t (*fn_oecc48_t)(uint32_t session, const void *data_addr, uint32_t data_len,
                                uint32_t is_encrypted, const void *iv, uint32_t block_offset,
                                const shim_dest_buffer_desc_t *out_buffer,
                                const void *pattern, uint32_t subsample_flags);

uint32_t _oecc48(uint32_t session, const void *data_addr, uint32_t data_len,
                 uint32_t is_encrypted, const void *iv, uint32_t block_offset,
                 const shim_dest_buffer_desc_t *out_buffer,
                 const void *pattern, uint32_t subsample_flags) {
    static fn_oecc48_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_oecc48_t)resolve_sym("_oecc48");
    if (!real_fn) return 28;

    shim_dest_buffer_desc_t local_desc;
    shim_native_handle_t local_nh;
    const shim_dest_buffer_desc_t *wrapped_out =
            prepare_dest_buffer(session, is_encrypted ? NULL : data_addr, data_len, out_buffer,
                                &local_desc, &local_nh);

    return real_fn(session, data_addr, data_len, is_encrypted, iv, block_offset,
                   wrapped_out, pattern, subsample_flags);
}

/* OEMCrypto_DecryptCENCExtend */
typedef uint32_t (*fn_oecc1501_t)(uint32_t session, const void *data_addr, uint32_t data_len,
                                  uint32_t is_encrypted, const void *iv, uint32_t block_offset,
                                  const shim_dest_buffer_desc_t *out_buffer,
                                  const void *pattern, uint32_t subsample_flags);

uint32_t _oecc1501(uint32_t session, const void *data_addr, uint32_t data_len,
                   uint32_t is_encrypted, const void *iv, uint32_t block_offset,
                   const shim_dest_buffer_desc_t *out_buffer,
                   const void *pattern, uint32_t subsample_flags) {
    static fn_oecc1501_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_oecc1501_t)resolve_sym("_oecc1501");
    if (!real_fn) return 28;

    shim_dest_buffer_desc_t local_desc;
    shim_native_handle_t local_nh;
    const shim_dest_buffer_desc_t *wrapped_out =
            prepare_dest_buffer(session, is_encrypted ? NULL : data_addr, data_len, out_buffer,
                                &local_desc, &local_nh);

    return real_fn(session, data_addr, data_len, is_encrypted, iv, block_offset,
                   wrapped_out, pattern, subsample_flags);
}

/* OEMCrypto_CopyBuffer */
uint32_t _oecc93(uint32_t session, const void *data_addr, uint32_t data_len,
                 const shim_dest_buffer_desc_t *out_buffer, uint32_t subsample_flags) {
    static fn_oecc93_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_oecc93_t)resolve_sym("_oecc93");
    if (!real_fn) return 28;

    shim_dest_buffer_desc_t local_desc;
    shim_native_handle_t local_nh;
    const shim_dest_buffer_desc_t *wrapped_out =
            prepare_dest_buffer(session, data_addr, data_len, out_buffer, &local_desc, &local_nh);

    return real_fn(session, data_addr, data_len, wrapped_out, subsample_flags);
}

#ifdef OEMCRYPTO_V16
/* 32-bit OEMCrypto_SubSampleDescription */
typedef struct {
    uint32_t num_bytes_clear;
    uint32_t num_bytes_encrypted;
    uint8_t subsample_flags;
    uint32_t block_offset;
} shim_subsample_desc_t;

/* 32-bit OEMCrypto_SampleDescription */
typedef struct {
    const uint8_t *input_data;
    uint32_t input_data_length;
    shim_dest_buffer_desc_t output;
    uint8_t iv[16];
    const shim_subsample_desc_t *subsamples;
    uint32_t subsamples_length;
} shim_sample_desc_t;

_Static_assert(sizeof(shim_subsample_desc_t) == 0x10, "Wrong subsample size");
_Static_assert(sizeof(shim_sample_desc_t) == 0x30, "Wrong sample size");

/* OEMCrypto_DecryptCENC (v16) */
typedef uint32_t (*fn_oecc105_t)(uint32_t session, const shim_sample_desc_t *samples,
                                 uint32_t samples_length, const void *pattern);

uint32_t _oecc105(uint32_t session, const shim_sample_desc_t *samples, uint32_t samples_length,
                  const void *pattern) {
    static fn_oecc105_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_oecc105_t)resolve_sym("_oecc105");
    if (!real_fn) return 28;
    if (!samples || !samples_length) return real_fn(session, samples, samples_length, pattern);

    shim_sample_desc_t *local = calloc(samples_length, sizeof(*local));
    if (!local) return 28;

    for (uint32_t i = 0; i < samples_length; i++) {
        const shim_sample_desc_t *in = &samples[i];
        shim_dest_buffer_desc_t local_desc;
        shim_native_handle_t local_nh;

        /* The NAL unit header is in the clear part in front of the encrypted one. */
        uint32_t clear_len = in->subsamples && in->subsamples_length
                                     ? in->subsamples[0].num_bytes_clear : 0;
        if (clear_len > in->input_data_length) clear_len = in->input_data_length;

        local[i] = *in;
        local[i].output = *prepare_dest_buffer(session, clear_len ? in->input_data : NULL,
                                               clear_len, &in->output, &local_desc, &local_nh);
    }

    uint32_t ret = real_fn(session, local, samples_length, pattern);
    free(local);
    return ret;
}
#endif /* OEMCRYPTO_V16 */
