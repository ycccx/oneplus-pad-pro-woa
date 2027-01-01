/*
 * tb710adsp.sys v1.0.0.15 - OPD2404 (SM8650) ADSP PIL + GLINK/GPR staged bring-up driver.
 *
 * v1.0.0.14 adds M2: GLINK transport on SMEM items 478/479/480 using the UniXNU QcomGlink
 * state machine (stages 14-16). Stage 14 registers ONLY the passive PMIC_RTR_ADSP_APPS
 * channel (waits for the ADSP's OPEN); stage 15 registers/opens adsp_apps (initiator) only
 * after PMIC_RTR is up with remote intents; stage 16 sends the GPR pure query
 * APM_CMD_GET_SPF_STATE on adsp_apps and records the firmware reply.
 * v1.0.0.15: stage 9 zeroes the GLINK descriptor indices while the ADSP is halted (clean
 * rings on reboot); stage 15 finishes a remote-initiated adsp_apps OPEN that arrived before
 * the channel was registered (recorded rcid table in QcomGlink.c, RX-ring scan fallback).
 *
 * Design rules (learned from 05:1x M1 hard-hang):
 *  - PnP start NEVER touches ADSP hardware. All M1 actions run only via
 *    IOCTL_ADSP_RUN_STAGE from user mode (adsp_ctl.exe), one stage per call.
 *  - Strict prerequisite bitmask (g_DoneMask). Failed QMP / RPMh / PAS steps
 *    stop progression and never fall through to carveout writes or AUTH.
 *  - PAS_INIT_IMAGE + PAS_MEM_SETUP (for QCOM_MDT_RELOCATABLE flag 0x08000000)
 *    + WriteCombined segment placement using QcomMdt rules (base + (pa - minPa)).
 *  - QMP uses UniXNU QcomQmp.c exact handshake state machine and 0x64 message.
 *  - RPMh links UniXNU QcomRpmh.c directly (active request on TCS1).
 *  - Every micro-step writes a flush-through checkpoint to BOTH
 *      C:\Users\Public\tb710_adsp.log (append, flushed)
 *      C:\Users\Public\tb710_step.txt (overwritten single-line latest marker)
 */
#include "win_nt_min.h"
#include "winsheng_klog.h"
#include "QcomScm.h"
#include "QcomRpmh.h"
#include "QcomGlink.h"
#include <stdint.h>
#include <stddef.h>

DLLIMPORT BOOLEAN NTAPI IoForwardIrpSynchronously(PDEVICE_OBJECT DeviceObject, PIRP Irp);

#define PA_SMEM_BASE            0x81D00000ULL
#define SZ_SMEM                 0x00200000U
#define SZ_SMEM_TOC             0x00001000U
#define TOC_MAGIC               0x434F5424U
#define PART_MAGIC              0x54525024U
#define SMEM_CANARY             0xA5A5U
#define SMEM_HOST_APPS          0U
#define SMEM_HOST_ADSP          2U
#define SMEM_GLINK_DESC         478U
#define SMEM_GLINK_FIFO_0       479U
#define SMEM_GLINK_FIFO_1       480U
#define SMEM_SMP2P_IN           443U
#define SMEM_SMP2P_OUT          429U
#define SMEM_SMP2P_CRASH        423U
#define SMP2P_MAGIC             0x504D5324U
#define SMP2P_ITEM_BYTES        340U  /* 20 + 20*16 */
#define PA_CMD_DB_BASE          0x81C60000ULL
#define SZ_CMD_DB               0x00020000U

#define PA_TCSR_MUTEX3          0x01F43000ULL
#define PA_IPCC_BASE            0x00406000ULL
#define SZ_IPCC                 0x00001000U
#define IPCC_SEND_OFF           0x000CU
#define IPCC_ID_AOP_QMP         0x00000000U  /* client 0 (AOP), signal 0 (QMP) */
#define IPCC_ID_ADSP_SMP2P      0x00030002U  /* client 3 (ADSP), signal 2 (SMP2P) */
#define IPCC_ID_ADSP_GLINK      0x00030000U  /* client 3 (ADSP), signal 0 (GLINK) */
#define PA_QMP_BASE             0x0C300000ULL
#define SZ_QMP                  0x00000400U
#define QMP_MAGIC               0x4D41494CU
#define QMP_UP                  0x0000FFFFU
#define QMP_MSG_LEN             0x64U

#define PA_RSC_DRV2_BASE        0x17A20000ULL
#define SZ_RSC_DRV2             0x00010000U
#define RSC_TCS_BASE            0x0D00U
#define RSC_TCS_FOR_ADSP        1U           /* TCS0=WiFi/GPU, TCS2=QcomIris; UniXNU ADSP uses TCS1 */

#define PA_ADSP_DTB_BASE        0x9DE80000ULL
#define SZ_ADSP_DTB_REGION      0x00080000U
#define PA_ADSP_FW_BASE         0x9DF00000ULL
#define SZ_ADSP_FW_REGION       0x05280000U
#define PAS_ID_ADSP             1U
#define PAS_ID_ADSP_DTB         36U
#define QCOM_MDT_TYPE_MASK      (7U << 24)
#define QCOM_MDT_TYPE_HASH      (2U << 24)
#define QCOM_MDT_RELOCATABLE    (1U << 27)

#define ADSP_FW_DIR             L"\\??\\C:\\caihong\\adsp\\fw"
#define ADSP_POOL_TAG           0x50534441U  /* 'ASPD' */

#define IOCTL_ADSP_GET_STATUS   0x222400UL
#define IOCTL_ADSP_RUN_STAGE    0x222404UL
#define ADSP_STATUS_MAGIC       0x54424453UL /* 'TDBS' */

static const WCHAR g_LogPath[]   = L"\\??\\C:\\Users\\Public\\tb710_adsp.log";
static const WCHAR g_StepPath[]  = L"\\??\\C:\\Users\\Public\\tb710_step.txt";
static const WCHAR g_DevName[]   = L"\\Device\\Tb710AdspPil";
static const WCHAR g_SymLink[]   = L"\\DosDevices\\Tb710AdspPil";
static WINSHENG_KLOG g_Log;

static uint32_t g_DoneMask = 0;
static volatile LONG g_Busy = 0;
static PVOID  g_MetaDtbVa = NULL;   static uint32_t g_MetaDtbSz = 0;   static uint32_t g_MetaDtbBytes = 0;
static PVOID  g_MetaAdspVa = NULL;  static uint32_t g_MetaAdspSz = 0;  static uint32_t g_MetaAdspBytes = 0;
static int64_t  g_LastScmX0 = 0; static uint64_t g_LastScmX1 = 0;

/* ---- M2: GLINK (+GPR) state, persistent across IOCTL stage calls ---- */
#define GLINK_PMIC_INTENT_SIZE    512U
#define GLINK_PMIC_INTENT_COUNT   8U
#define GLINK_ADSP_INTENT_SIZE    4096U
#define GLINK_ADSP_INTENT_COUNT   8U
#define GPR_HDR_LEN               24U
#define GPR_APM_CMD_GET_SPF_STATE      0x01001021U
#define GPR_APM_CMD_RSP_GET_SPF_STATE  0x02001007U
#define GPR_IBASIC_RSP_RESULT          0x02001005U
#define GPR_APM_PORT              1U
#define GPR_APPS_SRC_PORT         0x2000U
#define GPR_FIRST_TOKEN           0x77U
#define GPR_RX_RECS               4U

static QcomGlink g_Glink;
static QcomGlinkChannel *g_GlinkPmic = NULL;
static QcomGlinkChannel *g_GlinkAdsp = NULL;
static volatile uint8_t *g_GlinkSmem = NULL;
static uint32_t g_GlinkInited = 0;
static uint8_t g_PmicIntentBuf[GLINK_PMIC_INTENT_SIZE * GLINK_PMIC_INTENT_COUNT];
static uint8_t g_AdspIntentBuf[GLINK_ADSP_INTENT_SIZE * GLINK_ADSP_INTENT_COUNT];

typedef struct {
    uint32_t len, opcode, token;
    uint32_t w[8];
} GPR_RX_REC;
static GPR_RX_REC g_GprRx[GPR_RX_RECS];
static uint32_t g_GprRxCount = 0;
static uint32_t g_GprRspValid = 0;
static uint32_t g_GprRspOpcode = 0;
static uint32_t g_GprRspToken = 0;
static uint32_t g_GprRspLen = 0;
static uint32_t g_GprRspW[8] = {0};
static uint32_t g_PmicRxCount = 0;
static uint32_t g_GprPending = 0;
static uint32_t g_GprNextToken = GPR_FIRST_TOKEN;
static uint32_t g_GprSentToken = 0;
static void glink_free_host(void);

typedef struct _ADSP_EXT {
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT pdo;
    PDEVICE_OBJECT lower;
    BOOLEAN started;
} ADSP_EXT;

/* all-u32 layout so kernel and user-mode structs are layout-identical */
typedef struct _ADSP_STAGE_OUT {
    uint32_t stage;
    int32_t  rc;
    uint32_t done_mask;
    uint32_t scm_x0_lo, scm_x0_hi, scm_x1_lo, scm_x1_hi;
    uint32_t extra0, extra1, extra2, extra3;
} ADSP_STAGE_OUT;

typedef struct _ADSP_STATUS_OUT {
    uint32_t magic, done_mask;
    uint32_t smem_toc_ok, item429_found, item443_found, slave_kernel_val;
    uint32_t item478_found, item479_found, item480_found, item480_size;
    uint32_t qmp_magic, qmp_ver, qmp_mcore_link, qmp_mcore_link_ack, qmp_mcore_ch, qmp_mcore_ch_ack;
    uint32_t qmp_ucore_ch, qmp_ucore_ch_ack, qmp_box_used;
    uint32_t meta_dtb_loaded, meta_adsp_loaded, crash_found;
} ADSP_STATUS_OUT;

/* minimal memset/memcpy in case compiler emits calls despite -fno-builtin */
void *memset(void *d, int c, size_t n) {
    uint8_t *p = (uint8_t *)d; for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c; return d;
}
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *a = (uint8_t *)d; const uint8_t *b = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) a[i] = b[i]; return d;
}

/* ------------------------------------------------------------------ */
/* low level helpers                                                   */
/* ------------------------------------------------------------------ */
static void dmb_sy(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static uint32_t rd32(const volatile uint8_t *b, uint32_t off) {
    return *(const volatile uint32_t *)(b + off);
}
static uint16_t rd16(const volatile uint8_t *b, uint32_t off) {
    return (uint16_t)((uint16_t)b[off] | ((uint16_t)b[off + 1] << 8));
}
static void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(b + off) = v;
}
static void wr16(volatile uint8_t *b, uint32_t off, uint16_t v) {
    b[off] = (uint8_t)(v & 0xFFU); b[off + 1] = (uint8_t)((v >> 8) & 0xFFU);
}
static void zero_volatile(volatile uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}
static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static volatile uint8_t *map_io(uint64_t pa, uint32_t sz) {
    PHYSICAL_ADDRESS p; p.QuadPart = (LONGLONG)pa;
    return (volatile uint8_t *)MmMapIoSpace(p, sz, MmNonCached);
}
static volatile uint8_t *map_wc(uint64_t pa, uint32_t sz) {
    PHYSICAL_ADDRESS p; p.QuadPart = (LONGLONG)pa;
    return (volatile uint8_t *)MmMapIoSpace(p, sz, MmWriteCombined);
}
static void sleep_ms(uint32_t ms) {
    LARGE_INTEGER li; li.QuadPart = -(LONGLONG)ms * 10000LL;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &li);
}
static void clean_to_poc(const volatile void *addr, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = (uintptr_t)4U << ((ctr >> 16) & 0xFU);
    if (line < 16U) line = 64U;
    uintptr_t p = (uintptr_t)addr & ~(line - 1U);
    uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    dsb_sy();
}

/* Direct write-through tiny file writer (works even if g_Log is full). */
static void write_small(const WCHAR *path, const char *buf, uint32_t len) {
    UNICODE_STRING us; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb; HANDLE h = NULL;
    LARGE_INTEGER off; off.QuadPart = 0;
    RtlInitUnicodeString(&us, path);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                                 FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 FILE_OVERWRITE_IF, FILE_WRITE_THROUGH | FILE_SYNCHRONOUS_IO_NONALERT,
                                 NULL, 0))) return;
    (void)ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)buf, len, &off, NULL);
    (void)ZwClose(h);
}

static uint32_t g_StepSeq = 0;
static uint32_t g_CurStage = 0;
static void ckpt(const char *tag, uint32_t a, uint32_t b) {
    char tmp[256];
    uint32_t n = 0;
    const char *pfx = "S";
    tmp[n++] = pfx[0];
    tmp[n++] = (char)('0' + (g_CurStage / 10U) % 10U);
    tmp[n++] = (char)('0' + g_CurStage % 10U);
    tmp[n++] = '#';
    uint32_t seq = ++g_StepSeq;
    char num[16]; int k = 0;
    if (!seq) num[k++] = '0';
    while (seq) { num[k++] = (char)('0' + seq % 10U); seq /= 10U; }
    while (k) tmp[n++] = num[--k];
    tmp[n++] = ' ';
    while (*tag && n < 210U) tmp[n++] = *tag++;
    const char *hx = "0123456789ABCDEF";
    tmp[n++] = ' '; tmp[n++] = '0'; tmp[n++] = 'x';
    for (int s = 28; s >= 0; s -= 4) tmp[n++] = hx[(a >> s) & 0xFU];
    tmp[n++] = ' ';
    tmp[n++] = '0'; tmp[n++] = 'x';
    for (int s = 28; s >= 0; s -= 4) tmp[n++] = hx[(b >> s) & 0xFU];
    tmp[n++] = '\r'; tmp[n++] = '\n';
    write_small(g_StepPath, tmp, n);

    klog_str(&g_Log, tmp);
    klog_flush(&g_Log, g_LogPath);
}

static void log_hex(const char *s, uint32_t v) {
    klog_str(&g_Log, s); klog_hex32(&g_Log, v); klog_nl(&g_Log);
}

/* ------------------------------------------------------------------ */
/* SCM                                                                 */
/* ------------------------------------------------------------------ */
typedef struct { int64_t x0; uint64_t x1; } SCM_RET;

static SCM_RET scm_pil(uint32_t cmd, unsigned cnt, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint32_t args) {
    SCM_RET res; res.x0 = -1; res.x1 = 0;
    uint32_t arginfo = args ? args : qcom_scm_args(cnt, 0, 0, 0);
    for (unsigned busy = 0; busy < 20U; busy++) {
        uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd), sess = 0;
        for (unsigned r = 0; r < 100000U; r++) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = d;
            register uint64_t x6 __asm__("x6") = sess;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res.x0 = (int64_t)x0; res.x1 = x1;
            if (res.x0 != QCOM_SCM_INTERRUPTED) break;
            fn = QCOM_SCM_INTERRUPTED; sess = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        sleep_ms(30U);
    }
    g_LastScmX0 = res.x0; g_LastScmX1 = res.x1;
    return res;
}

static void kick_ipcc(uint32_t value) {
    volatile uint8_t *ipcc = map_io(PA_IPCC_BASE, SZ_IPCC);
    if (!ipcc) return;
    *(volatile uint32_t *)(ipcc + IPCC_SEND_OFF) = value;
    dsb_sy();
    MmUnmapIoSpace((PVOID)ipcc, SZ_IPCC);
}

/* ------------------------------------------------------------------ */
/* SMEM helpers (layout per UniXNU QcomSmem.c)                         */
/* ------------------------------------------------------------------ */
static BOOLEAN smem_part_find(const volatile uint8_t *smem, uint16_t tgt_h0, uint16_t tgt_h1,
                              uint32_t *outPoff, uint32_t *outPsz, uint32_t *outCacheline) {
    uint32_t toc = SZ_SMEM - SZ_SMEM_TOC;
    if (rd32(smem, toc) != TOC_MAGIC || rd32(smem, toc + 4U) != 1U) return FALSE;
    uint32_t count = rd32(smem, toc + 8U);
    if (count > (SZ_SMEM_TOC - 32U) / 48U) return FALSE;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t e = toc + 32U + i * 48U;
        uint32_t off = rd32(smem, e), sz = rd32(smem, e + 4U);
        uint32_t hosts = rd32(smem, e + 12U), cl = rd32(smem, e + 16U);
        uint16_t h0 = (uint16_t)(hosts & 0xFFFFU), h1 = (uint16_t)(hosts >> 16);
        if (!off || !sz) continue;
        if (!((h0 == tgt_h0 && h1 == tgt_h1) || (h0 == tgt_h1 && h1 == tgt_h0))) continue;
        if (off > toc || sz < 64U || sz > toc - off) continue;
        if (rd32(smem, off) != PART_MAGIC) return FALSE;
        *outPoff = off; *outPsz = sz;
        *outCacheline = cl ? cl : 8U;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN smem_find_in_part(const volatile uint8_t *smem, uint32_t poff, uint32_t psz, uint32_t cl,
                                 uint16_t item, uint32_t *outOff, uint32_t *outSz) {
    uint32_t end = rd32(smem, poff + 12U);
    uint32_t at = 32U;
    while (at < end) {
        if (at + 16U > end || at + 16U > psz) return FALSE;
        uint32_t w0 = rd32(smem, poff + at), bytes = rd32(smem, poff + at + 4U);
        uint32_t pads = rd32(smem, poff + at + 8U);
        if ((w0 & 0xFFFFU) != SMEM_CANARY) return FALSE;
        if ((uint64_t)at + 16U + (pads >> 16) + bytes > end) return FALSE;
        if ((uint16_t)(w0 >> 16) == item) {
            if ((pads & 0xFFFFU) > bytes) return FALSE;
            *outOff = poff + at + 16U + (pads >> 16);
            *outSz = bytes - (pads & 0xFFFFU);
            return TRUE;
        }
        at += 16U + (pads >> 16) + bytes;
    }
    /* cached list grows down from psz */
    if (cl < 8U || cl > 256U || (cl & (cl - 1U)) != 0U) cl = 8U;
    uint32_t hdr = (16U + cl - 1U) & ~(cl - 1U);
    uint32_t last = rd32(smem, poff + 16U);
    if (psz < hdr) return FALSE;
    uint32_t e = psz - hdr;
    while (e > last) {
        uint32_t w0 = rd32(smem, poff + e), bytes = rd32(smem, poff + e + 4U), pads = rd32(smem, poff + e + 8U);
        if ((w0 & 0xFFFFU) != SMEM_CANARY || bytes > e || (pads & 0xFFFFU) > bytes) return FALSE;
        if ((uint16_t)(w0 >> 16) == item) {
            *outOff = poff + e - bytes; *outSz = bytes - (pads & 0xFFFFU);
            return TRUE;
        }
        if (e < bytes + hdr) return FALSE;
        e -= bytes + hdr;
    }
    return FALSE;
}

static BOOLEAN smem_find_item(const volatile uint8_t *smem, uint16_t h0, uint16_t h1, uint16_t item,
                              uint32_t *outOff, uint32_t *outSz) {
    uint32_t poff = 0, psz = 0, cl = 8;
    if (!smem_part_find(smem, h0, h1, &poff, &psz, &cl)) return FALSE;
    return smem_find_in_part(smem, poff, psz, cl, item, outOff, outSz);
}

static BOOLEAN smem_find_any_part(const volatile uint8_t *smem, uint16_t item, uint32_t *outOff, uint32_t *outSz) {
    /* NEVER scan all TOC partitions: foreign private SMEM partitions are XPU-protected
       and reading them causes External Abort (bugcheck 0x124, param1 0x11).
       Only query APPS<->ADSP private partition and GLOBAL (0xFFFE,0xFFFE) partition,
       matching UniXNU part crash(423) and readCrashReason(). */
    if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, item, outOff, outSz)) return TRUE;
    if (smem_find_item(smem, 0xFFFEU, 0xFFFEU, item, outOff, outSz)) return TRUE;
    return FALSE;
}

static BOOLEAN smem_alloc_item(volatile uint8_t *smem, uint16_t h0, uint16_t h1, uint16_t item, uint32_t reqSize,
                               uint32_t *outOff, uint32_t *outSz) {
    uint32_t poff = 0, psz = 0, cl = 8;
    if (!smem_part_find(smem, h0, h1, &poff, &psz, &cl)) return FALSE;
    if (smem_find_in_part(smem, poff, psz, cl, item, outOff, outSz)) return TRUE;

    volatile uint8_t *mtx = map_io(PA_TCSR_MUTEX3, 0x1000U);
    if (!mtx) return FALSE;
    BOOLEAN locked = FALSE;
    for (uint32_t i = 0; i < 1000U; i++) {
        *(volatile uint32_t *)mtx = 1U; dmb_sy();
        if (*(volatile uint32_t *)mtx == 1U) { locked = TRUE; break; }
        KeStallExecutionProcessor(10U);
    }
    BOOLEAN ok = FALSE;
    if (locked) {
        if (smem_find_in_part(smem, poff, psz, cl, item, outOff, outSz)) {
            ok = TRUE;
        } else {
            uint32_t at = rd32(smem, poff + 12U);  /* end of uncached list */
            uint32_t freeC = rd32(smem, poff + 16U);
            uint32_t aligned = (reqSize + 7U) & ~7U;
            if (at >= 32U && at <= freeC && freeC <= psz && (uint64_t)at + 16U + aligned <= freeC) {
                wr32(smem, poff + at, SMEM_CANARY | ((uint32_t)item << 16));
                wr32(smem, poff + at + 4U, aligned);
                wr32(smem, poff + at + 8U, aligned - reqSize);
                wr32(smem, poff + at + 12U, 0U);
                zero_volatile(smem + poff + at + 16U, aligned);
                dmb_sy();
                wr32(smem, poff + 12U, at + 16U + aligned);  /* publish free mark last */
                dmb_sy();
                *outOff = poff + at + 16U;
                *outSz = reqSize;
                ok = TRUE;
            }
        }
        *(volatile uint32_t *)mtx = 0U;
        dmb_sy();
    }
    MmUnmapIoSpace((PVOID)mtx, 0x1000U);
    return ok;
}

static int smp2p_find_named(const volatile uint8_t *smem, uint32_t off, uint32_t sz, const char *name) {
    if (sz < 20U || rd32(smem, off) != SMP2P_MAGIC) return -1;
    uint32_t valid = rd32(smem, off + 12U) >> 16;
    if (valid > 16U) valid = 16U;
    for (uint32_t i = 0; i < valid; i++) {
        uint32_t eo = off + 20U + i * 20U;
        if (eo + 20U > off + sz) break;
        uint32_t k = 0;
        while (k < 16U && name[k] && (char)((rd32(smem, eo + (k / 4U) * 4U) >> (8U * (k % 4U))) & 0xFFU) == name[k]) k++;
        if (name[k] == 0 && (k == 16U || ((rd32(smem, eo + (k / 4U) * 4U) >> (8U * (k % 4U))) & 0xFFU) == 0)) return (int)i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Stage 1: SMP2P item 429 + master-kernel entry + kick                 */
/* ------------------------------------------------------------------ */
static int stage1_smp2p(void) {
    ckpt("smem_map", 0, 0);
    volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
    if (!smem) return -10;
    uint32_t off = 0, sz = 0;
    BOOLEAN existed = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_OUT, &off, &sz);
    ckpt("smem_lookup_429", existed ? 1U : 0U, off);
    if (!existed) {
        if (!smem_alloc_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_OUT, SMP2P_ITEM_BYTES, &off, &sz)) {
            ckpt("smem_alloc_429_FAIL", 0, 0);
            MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
            return -11;
        }
        ckpt("smem_alloc_429_OK", off, sz);
    }
    if (sz < SMP2P_ITEM_BYTES || (off & 7U)) {
        MmUnmapIoSpace((PVOID)smem, SZ_SMEM); return -12;
    }
    volatile uint8_t *item = smem + off;
    /* init out item per UniXNU QcomSmp2p.c (only if not already $SMP with entry) */
    int idx = -1;
    if (rd32(item, 0) != SMP2P_MAGIC || (rd32(item, 12U) >> 16) == 0U) {
        ckpt("smp2p_init_hdr", 0, 0);
        zero_volatile(item, SMP2P_ITEM_BYTES);
        dmb_sy();
        wr32(item, 0U, SMP2P_MAGIC);
        wr32(item, 8U, SMEM_HOST_APPS | ((uint32_t)SMEM_HOST_ADSP << 16));
        wr32(item, 12U, 16U);
        wr32(item, 16U, 0U);
        dmb_sy();
        wr32(item, 4U, 1U | (1U << 8));  /* version 1, feature SSR_ACK */
        dmb_sy();
        idx = 0;
        wr32(item, 20U, (uint32_t)'m' | ((uint32_t)'a' << 8) | ((uint32_t)'s' << 16) | ((uint32_t)'t' << 24));
        wr32(item, 24U, (uint32_t)'e' | ((uint32_t)'r' << 8) | ((uint32_t)'-' << 16) | ((uint32_t)'k' << 24));
        wr32(item, 28U, (uint32_t)'e' | ((uint32_t)'r' << 8) | ((uint32_t)'n' << 16) | ((uint32_t)'e' << 24));
        wr32(item, 32U, (uint32_t)'l' | ((uint32_t)'\0' << 8) | ((uint32_t)'\0' << 16) | ((uint32_t)'\0' << 24));
        wr32(item, 36U, 0U);
        dmb_sy();
        wr32(item, 12U, 16U | (1U << 16));
        dmb_sy();
        ckpt("smp2p_entry_added", 0, rd32(item, 12U));
    } else {
        idx = smp2p_find_named(smem, off, sz, "master-kernel");
        ckpt("smp2p_already_init", (uint32_t)idx, rd32(item, 4U));
        if (idx < 0) {
            MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
            return -13;
        }
    }
    uint32_t magic = rd32(item, 0U), ver = rd32(item, 4U), cnt = rd32(item, 12U);
    klog_str(&g_Log, "s1 smp2p magic="); klog_hex32(&g_Log, magic);
    klog_str(&g_Log, " ver="); klog_hex32(&g_Log, ver);
    klog_str(&g_Log, " cnt="); klog_hex32(&g_Log, cnt); klog_nl(&g_Log);
    MmUnmapIoSpace((PVOID)smem, SZ_SMEM);

    ckpt("kick_smp2p_doorbell", IPCC_ID_ADSP_SMP2P, 0);
    kick_ipcc(IPCC_ID_ADSP_SMP2P);
    ckpt("kick_smp2p_done", 0, 0);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Stage 2: AOSS QMP open + load_state=on (UniXNU QcomQmp.c exact)      */
/* ------------------------------------------------------------------ */
#define QD_UCORE_LINK      (3U * 4U)
#define QD_UCORE_LINK_ACK  (4U * 4U)
#define QD_UCORE_CH        (5U * 4U)
#define QD_UCORE_CH_ACK    (6U * 4U)
#define QD_MCORE_LINK      (9U * 4U)
#define QD_MCORE_LINK_ACK  (10U * 4U)
#define QD_MCORE_CH        (11U * 4U)
#define QD_MCORE_CH_ACK    (12U * 4U)
#define QD_MCORE_SIZE      (13U * 4U)
#define QD_MCORE_OFFSET    (14U * 4U)

static uint32_t qmp_step(volatile uint8_t *ram, uint32_t *boxOff, int state) {
    uint32_t r;
    switch (state) {
    case 0: /* Idle */
        if (rd32(ram, 0U) != QMP_MAGIC || rd32(ram, 4U) != 1U) return 0xFFFFFFFFU; /* -1 bad desc */
        r = rd32(ram, QD_MCORE_OFFSET);
        uint32_t sz = rd32(ram, QD_MCORE_SIZE);
        if ((r & 3U) || sz < QMP_MSG_LEN + 4U || r < 0x3CU || r > 0x400U || sz > 0x400U - r) return 0xFFFFFFFFU;
        *boxOff = r;
        if (rd32(ram, QD_MCORE_LINK) == QMP_UP && rd32(ram, QD_MCORE_LINK_ACK) == QMP_UP &&
            rd32(ram, QD_MCORE_CH) == QMP_UP && rd32(ram, QD_UCORE_CH) == QMP_UP &&
            rd32(ram, QD_MCORE_CH_ACK) == QMP_UP) {
            return 4U; /* QcomQmpOpen */
        }
        wr32(ram, QD_UCORE_LINK_ACK, rd32(ram, QD_UCORE_LINK));
        wr32(ram, QD_MCORE_LINK, QMP_UP);
        dsb_sy();
        kick_ipcc(IPCC_ID_AOP_QMP);
        state = 1U;
        /* fallthrough */
    case 1: /* LinkWait */
        if (rd32(ram, QD_MCORE_LINK_ACK) != QMP_UP) return state;
        wr32(ram, QD_MCORE_CH, QMP_UP);
        dsb_sy();
        kick_ipcc(IPCC_ID_AOP_QMP);
        state = 2U;
        /* fallthrough */
    case 2: /* ChannelWait */
        if (rd32(ram, QD_UCORE_CH) != QMP_UP) return state;
        wr32(ram, QD_UCORE_CH_ACK, QMP_UP);
        dsb_sy();
        kick_ipcc(IPCC_ID_AOP_QMP);
        state = 3U;
        /* fallthrough */
    case 3: /* AckWait */
        if (rd32(ram, QD_MCORE_CH_ACK) != QMP_UP) return state;
        return 4U;
    case 5: /* Sending */
        if (rd32(ram, *boxOff) != 0U) return 5U;
        return 4U;
    default:
        return state;
    }
}

static int qmp_wait_open(volatile uint8_t *ram, uint32_t *boxOff, int *state, uint32_t timeoutMs) {
    uint32_t waited = 0;
    for (;;) {
        *state = (int)qmp_step(ram, boxOff, *state);
        if (*state == 4 || *state < 0) return (*state == 4) ? 0 : -1;
        if (waited >= timeoutMs) return -2;
        sleep_ms(5U);
        waited += 5U;
    }
}

static int stage2_qmp(void) {
    volatile uint8_t *qmp = map_io(PA_QMP_BASE, SZ_QMP);
    if (!qmp) return -20;
    uint32_t box = 0;
    int st = 0;
    ckpt("qmp_desc_read", rd32(qmp, 0U), rd32(qmp, QD_MCORE_OFFSET));
    log_hex("s2 qmp magic=", rd32(qmp, 0U));
    log_hex("s2 qmp ver=", rd32(qmp, 4U));
    log_hex("s2 mlink=", rd32(qmp, QD_MCORE_LINK));
    log_hex("s2 mlack=", rd32(qmp, QD_MCORE_LINK_ACK));
    log_hex("s2 mch=", rd32(qmp, QD_MCORE_CH));
    log_hex("s2 uch=", rd32(qmp, QD_UCORE_CH));
    log_hex("s2 box_off=", rd32(qmp, QD_MCORE_OFFSET));
    log_hex("s2 box_size=", rd32(qmp, QD_MCORE_SIZE));

    ckpt("qmp_open_begin", 0, 0);
    int rc = qmp_wait_open(qmp, &box, &st, 1500U);
    ckpt("qmp_open_end", (uint32_t)st, (uint32_t)rc);
    if (rc != 0) {
        klog_str(&g_Log, "s2 QMP open failed state="); klog_i32(&g_Log, st); klog_nl(&g_Log);
        MmUnmapIoSpace((PVOID)qmp, SZ_QMP);
        return -21;
    }

    static const char msg[] = "{class: image, res: load_state, name: adsp, val: on}";
    uint32_t words[QMP_MSG_LEN / 4U];
    for (unsigned i = 0; i < QMP_MSG_LEN / 4U; i++) words[i] = 0;
    unsigned n = 0;
    while (msg[n]) {
        if (n >= QMP_MSG_LEN - 1U) { MmUnmapIoSpace((PVOID)qmp, SZ_QMP); return -22; }
        words[n / 4U] |= (uint32_t)(uint8_t)msg[n] << (8U * (n % 4U));
        n++;
    }
    ckpt("qmp_send_begin_boxcheck", rd32(qmp, box), box);
    if (rd32(qmp, box) != 0U) {
        ckpt("qmp_box_busy_abandon_prev", rd32(qmp, box), 0);
        wr32(qmp, box, 0U); dsb_sy();
    }
    for (unsigned i = 0; i < QMP_MSG_LEN / 4U; i++) wr32(qmp, box + 4U + i * 4U, words[i]);
    dsb_sy();
    wr32(qmp, box, QMP_MSG_LEN);
    dsb_sy();
    kick_ipcc(IPCC_ID_AOP_QMP);

    uint32_t waited = 0;
    BOOLEAN sent = FALSE;
    while (waited < 1500U) {
        if (rd32(qmp, box) == 0U) { sent = TRUE; break; }
        sleep_ms(5U); waited += 5U;
    }
    ckpt("qmp_send_end", sent ? 1U : 0U, waited);
    if (!sent) {
        wr32(qmp, box, 0U); dsb_sy();
        MmUnmapIoSpace((PVOID)qmp, SZ_QMP);
        return -23;
    }
    MmUnmapIoSpace((PVOID)qmp, SZ_QMP);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Stage 3: RPMh proxy votes lcx/lmx/xo on TCS1 via QcomRpmh.c          */
/* ------------------------------------------------------------------ */
static int stage3_rpmh(void) {
    volatile uint8_t *rsc = map_io(PA_RSC_DRV2_BASE, SZ_RSC_DRV2);
    volatile uint8_t *db = map_io(PA_CMD_DB_BASE, SZ_CMD_DB);
    if (!rsc || !db) {
        if (rsc) MmUnmapIoSpace((PVOID)rsc, SZ_RSC_DRV2);
        if (db) MmUnmapIoSpace((PVOID)db, SZ_CMD_DB);
        return -30;
    }
    uint32_t drvId = rd32(rsc, 0U);
    QcomRscLayout layout = qcom_rsc_layout(drvId);
    ckpt("rpmh_drv_id", drvId, layout.control);
    klog_str(&g_Log, "s3 rsc drvId="); klog_hex32(&g_Log, drvId);
    klog_str(&g_Log, " tcs_stride="); klog_u32(&g_Log, layout.tcs_stride); klog_nl(&g_Log);

    QcomRpmhResource resLcx, resLmx, resXo;
    memset(&resLcx, 0, sizeof resLcx); memset(&resLmx, 0, sizeof resLmx); memset(&resXo, 0, sizeof resXo);
    int r1 = qcom_cmd_db_find((const uint8_t *)db, SZ_CMD_DB, "lcx.lvl", &resLcx);
    int r2 = qcom_cmd_db_find((const uint8_t *)db, SZ_CMD_DB, "lmx.lvl", &resLmx);
    int r3 = qcom_cmd_db_find((const uint8_t *)db, SZ_CMD_DB, "xo.lvl", &resXo);
    uint32_t lcx = 0, lmx = 0;
    int l1 = qcom_rpmh_level_index(&resLcx, 0x180U, &lcx);
    int l2 = qcom_rpmh_level_index(&resLmx, 0x180U, &lmx);
    klog_str(&g_Log, "s3 db r="); klog_u32(&g_Log, (uint32_t)r1); klog_str(&g_Log, ",");
    klog_u32(&g_Log, (uint32_t)r2); klog_str(&g_Log, ","); klog_u32(&g_Log, (uint32_t)r3);
    klog_str(&g_Log, " addrs="); klog_hex32(&g_Log, resLcx.address); klog_str(&g_Log, ",");
    klog_hex32(&g_Log, resLmx.address); klog_str(&g_Log, ","); klog_hex32(&g_Log, resXo.address); klog_nl(&g_Log);
    klog_str(&g_Log, "s3 lvls lcx="); klog_u32(&g_Log, lcx); klog_str(&g_Log, " lmx="); klog_u32(&g_Log, lmx); klog_nl(&g_Log);
    if (r1 || r2 || r3 || l1 || l2) {
        MmUnmapIoSpace((PVOID)db, SZ_CMD_DB); MmUnmapIoSpace((PVOID)rsc, SZ_RSC_DRV2);
        return -31;
    }

    /* enable irq for our TCS (per UniXNU ensureRpmhReady) */
    *(volatile uint32_t *)(rsc + RSC_TCS_BASE + 0U) |= (1U << RSC_TCS_FOR_ADSP);
    dmb_sy();

    uint32_t addrs[3] = { resLcx.address, resLmx.address, resXo.address };
    uint32_t vals[3]  = { lcx, lmx, 3U };
    unsigned cnt = 3U;
    QcomRpmhWrite writes[32], fin[8];
    unsigned n = qcom_rpmh_active_request(&layout, RSC_TCS_FOR_ADSP, addrs, vals, cnt, writes, 32U);
    if (!n) {
        MmUnmapIoSpace((PVOID)db, SZ_CMD_DB); MmUnmapIoSpace((PVOID)rsc, SZ_RSC_DRV2);
        return -32;
    }

    ckpt("rpmh_tcs1_trigger", n, cnt);
    uint32_t irqStatusBefore = rd32(rsc, RSC_TCS_BASE + layout.irq_status);
    for (unsigned i = 0; i < n; i++) {
        wr32(rsc, RSC_TCS_BASE + writes[i].offset, writes[i].value);
        dmb_sy();
    }

    uint32_t bit = 1U << RSC_TCS_FOR_ADSP;
    uint32_t waited = 0;
    BOOLEAN done = FALSE;
    while (waited < 100U) {
        uint32_t st = rd32(rsc, RSC_TCS_BASE + layout.irq_status);
        if (st & bit) { done = TRUE; break; }
        sleep_ms(1U); waited += 1U;
    }
    uint32_t irqStatusAfter = rd32(rsc, RSC_TCS_BASE + layout.irq_status);
    ckpt("rpmh_tcs1_done_poll", done ? 1U : 0U, irqStatusAfter);

    unsigned m = qcom_rpmh_finish(&layout, RSC_TCS_FOR_ADSP, fin, 8U);
    for (unsigned i = 0; i < m; i++) {
        wr32(rsc, RSC_TCS_BASE + fin[i].offset, fin[i].value);
        dmb_sy();
    }
    MmUnmapIoSpace((PVOID)db, SZ_CMD_DB);
    MmUnmapIoSpace((PVOID)rsc, SZ_RSC_DRV2);
    klog_str(&g_Log, "s3 rpmh done="); klog_u32(&g_Log, done ? 1U : 0U);
    klog_str(&g_Log, " irqBefore="); klog_hex32(&g_Log, irqStatusBefore);
    klog_str(&g_Log, " irqAfter="); klog_hex32(&g_Log, irqStatusAfter); klog_nl(&g_Log);
    /* Per UniXNU marble vote(): TCS request takes effect on hardware even when the
       done interrupt bit is not observed (polling without ISR). Log done in ckpt;
       accept as long as TCS writes completed. */
    return 0;
}

/* ------------------------------------------------------------------ */
/* PAS helpers (UniXNU authenticateHeader + loadSegments rules)         */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t pa, fs, ms, flags;
} SEG_PH;

typedef struct {
    uint32_t phnum;
    uint32_t hdrSize;     /* phdr[0].file_size = ELF header + phdrs */
    uint32_t metaBytes;   /* hdrSize + hash file_size (== mdt file size) */
    uint32_t hashIdx;
    uint64_t minPa, maxEnd;
    uint32_t relocatable;
    SEG_PH seg[64];
} MDT_INFO;

static int parse_mdt_info(const uint8_t *mdt, uint32_t mdtLen, MDT_INFO *mi) {
    memset(mi, 0, sizeof *mi);
    if (mdtLen < 52U || mdt[0] != 0x7F || mdt[1] != 'E' || mdt[2] != 'L' || mdt[3] != 'F' || mdt[4] != 1 || mdt[5] != 1)
        return -1;
    uint32_t phoff = le32(mdt + 28);
    uint32_t phentsize = le16(mdt + 42);
    uint32_t phnum = le16(mdt + 44);
    if (phentsize != 32U || phnum == 0U || phnum > 64U || phoff + phnum * 32U > mdtLen) return -2;
    mi->phnum = phnum;
    mi->hashIdx = 0xFFFFFFFFU;
    mi->minPa = 0xFFFFFFFFFFFFFFFFULL;
    mi->maxEnd = 0;
    for (uint32_t i = 0; i < phnum; i++) {
        const uint8_t *p = mdt + phoff + i * 32U;
        uint32_t type = le32(p), fl = le32(p + 24), pa = le32(p + 12);
        uint32_t fs = le32(p + 16), ms = le32(p + 20);
        mi->seg[i].pa = pa; mi->seg[i].fs = fs; mi->seg[i].ms = ms; mi->seg[i].flags = fl;
        if (i == 0U) mi->hdrSize = fs;
        if ((fl & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH) {
            if (mi->hashIdx == 0xFFFFFFFFU) mi->hashIdx = i;
            continue;
        }
        if (type != 1U || !ms) continue;
        if (fs > ms) return -3;
        mi->seg[i].flags |= 0x40000000U; /* internal marker: loadable segment */
        if (fl & QCOM_MDT_RELOCATABLE) mi->relocatable = 1;
        if ((uint64_t)pa < mi->minPa) mi->minPa = pa;
        if ((uint64_t)pa + ms > mi->maxEnd) mi->maxEnd = (uint64_t)pa + ms;
    }
    if (mi->hashIdx == 0xFFFFFFFFU || mi->hdrSize < phoff + phnum * 32U) return -4;
    mi->metaBytes = mi->hdrSize + mi->seg[mi->hashIdx].fs;
    if (mi->metaBytes > mdtLen) return -5;
    return 0;
}

static HANDLE fw_open_name(const WCHAR *imgName, uint32_t segIdx, BOOLEAN isMdt) {
    WCHAR path[320]; uint32_t n = 0;
    const WCHAR *p = ADSP_FW_DIR;
    while (p[n]) { path[n] = p[n]; n++; }
    path[n++] = L'\\';
    const WCHAR *q = imgName;
    while (*q && n < 300U) path[n++] = *q++;
    if (isMdt) {
        path[n++] = L'.'; path[n++] = L'm'; path[n++] = L'd'; path[n++] = L't';
    } else {
        path[n++] = L'.'; path[n++] = L'b';
        path[n++] = (WCHAR)(L'0' + (segIdx / 10U) % 10U);
        path[n++] = (WCHAR)(L'0' + segIdx % 10U);
    }
    path[n] = 0;
    UNICODE_STRING u; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK isb; HANDLE h = NULL;
    RtlInitUnicodeString(&u, path);
    InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, GENERIC_READ, &oa, &isb, NULL, 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                 FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0))) return NULL;
    return h;
}

typedef struct _ADSP_FILE_STD_INFO {
    uint64_t AllocationSize;
    uint64_t EndOfFile;
    uint32_t NumberOfLinks;
    BOOLEAN DeletePending;
    BOOLEAN Directory;
} ADSP_FILE_STD_INFO;

static BOOLEAN read_entire_file(HANDLE fh, uint8_t *dst, uint32_t want, uint32_t *outLen) {
    uint32_t done = 0;
    uint32_t target = want;
    IO_STATUS_BLOCK isb;
    ADSP_FILE_STD_INFO fsi;
    memset(&fsi, 0, sizeof fsi);
    DLLIMPORT NTSTATUS NTAPI ZwQueryInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
    if (NT_SUCCESS(ZwQueryInformationFile(fh, &isb, &fsi, (ULONG)sizeof fsi, (ULONG)5 /* FileStandardInformation */)) &&
        fsi.EndOfFile > 0 && fsi.EndOfFile <= (uint64_t)want) {
        target = (uint32_t)fsi.EndOfFile;
    }
    while (done < target) {
        LARGE_INTEGER off; off.QuadPart = (LONGLONG)done;
        uint32_t chunk = target - done;
        NTSTATUS st = ZwReadFile(fh, NULL, NULL, NULL, &isb, dst + done, chunk, &off, NULL);
        if (st == (NTSTATUS)0xC0000011L) break; /* STATUS_END_OF_FILE: keep bytes already read */
        if (!NT_SUCCESS(st)) { *outLen = done; return FALSE; }
        if (isb.Information == 0U) break;
        done += (uint32_t)isb.Information;
    }
    *outLen = done;
    return done > 0U;
}

static int pas_init_and_setup(const WCHAR *imgName, uint32_t pasId, uint64_t carveBase, uint32_t carveSz,
                              PVOID *metaVaSlot, uint32_t *metaSzSlot, uint32_t *metaBytesSlot,
                              MDT_INFO *outInfo) {
    WCHAR mdtName[16];
    mdtName[0] = imgName[0]; mdtName[1] = 0;
    for (int i = 1; imgName[i] && i < 14; i++) { mdtName[i] = imgName[i]; mdtName[i + 1] = 0; }
    HANDLE fh = fw_open_name(imgName, 0, TRUE);
    if (!fh) { ckpt("fw_open_mdt_FAIL", pasId, 0); return -40; }

    uint8_t *tmp = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 65536U, ADSP_POOL_TAG);
    if (!tmp) { ZwClose(fh); return -41; }
    uint32_t got = 0;
    BOOLEAN okRead = read_entire_file(fh, tmp, 65536U, &got);
    ZwClose(fh);
    if (!okRead || got < 52U) { ExFreePoolWithTag(tmp, ADSP_POOL_TAG); return -42; }

    MDT_INFO mi;
    int pr = parse_mdt_info(tmp, got, &mi);
    uint32_t span = (uint32_t)(((mi.maxEnd + 0xFFFULL) & ~0xFFFULL) - mi.minPa);
    klog_str(&g_Log, "s pas parse "); klog_str(&g_Log, imgName == NULL ? "" : "");
    klog_u32(&g_Log, pasId);
    klog_str(&g_Log, " pr="); klog_i32(&g_Log, pr);
    klog_str(&g_Log, " minPa="); klog_hex32(&g_Log, (uint32_t)mi.minPa);
    klog_str(&g_Log, " span="); klog_hex32(&g_Log, span);
    klog_str(&g_Log, " relo="); klog_u32(&g_Log, mi.relocatable);
    klog_str(&g_Log, " metaB="); klog_u32(&g_Log, mi.metaBytes); klog_nl(&g_Log);
    if (pr != 0) { ExFreePoolWithTag(tmp, ADSP_POOL_TAG); return -43; }
    if (mi.minPa < carveBase || span > carveSz || (mi.minPa - carveBase) != 0) {
        ckpt("pas_minpa_mismatch", (uint32_t)mi.minPa, (uint32_t)carveBase);
        ExFreePoolWithTag(tmp, ADSP_POOL_TAG);
        return -44;
    }

    uint32_t metaAlloc = (mi.metaBytes + 0xFFFU) & ~0xFFFU;
    if (*metaVaSlot) {
        MmFreeContiguousMemorySpecifyCache(*metaVaSlot, *metaSzSlot, MmCached);
        *metaVaSlot = NULL;
    }
    PHYSICAL_ADDRESS lo, hi, bd;
    lo.QuadPart = 0; hi.QuadPart = 0xFFFFFFFFLL; bd.QuadPart = 0;
    PVOID mva = MmAllocateContiguousMemorySpecifyCache(metaAlloc, lo, hi, bd, MmCached);
    if (!mva) { ExFreePoolWithTag(tmp, ADSP_POOL_TAG); return -45; }
    memset(mva, 0, metaAlloc);
    memcpy(mva, tmp, mi.metaBytes);
    ExFreePoolWithTag(tmp, ADSP_POOL_TAG);
    clean_to_poc(mva, metaAlloc);
    uint64_t mpa = (uint64_t)MmGetPhysicalAddress(mva).QuadPart;
    *metaVaSlot = mva; *metaSzSlot = metaAlloc; *metaBytesSlot = mi.metaBytes;
    ckpt("pas_init_image_call", pasId, (uint32_t)mpa);
    SCM_RET r = scm_pil(QCOM_SCM_PAS_INIT_IMAGE, 2, pasId, mpa, 0, 0, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0));
    klog_str(&g_Log, "s INIT_IMAGE("); klog_u32(&g_Log, pasId);
    klog_str(&g_Log, ") x0="); klog_hex32(&g_Log, (uint32_t)r.x0);
    klog_str(&g_Log, " x1="); klog_hex32(&g_Log, (uint32_t)r.x1); klog_nl(&g_Log);
    ckpt("pas_init_image_ret", (uint32_t)r.x0, (uint32_t)r.x1);
    if (r.x0 != 0 || r.x1 != 0) {
        /* A previous driver instance may have left this PAS image in INIT_IMAGE state.
           Clean it with PAS_SHUTDOWN (result ignored) and retry INIT_IMAGE once. */
        SCM_RET sd = scm_pil(QCOM_SCM_PAS_SHUTDOWN, 1, pasId, 0, 0, 0, qcom_scm_args(1, 0, 0, 0));
        ckpt("pas_shutdown_retry_before_init", (uint32_t)sd.x0, (uint32_t)sd.x1);
        clean_to_poc(mva, metaAlloc);
        r = scm_pil(QCOM_SCM_PAS_INIT_IMAGE, 2, pasId, mpa, 0, 0, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0));
        ckpt("pas_init_image_retry_ret", (uint32_t)r.x0, (uint32_t)r.x1);
        if (r.x0 != 0 || r.x1 != 0) return -46;
    }

    if (mi.relocatable) {
        ckpt("pas_mem_setup_call", pasId, span);
        r = scm_pil(QCOM_SCM_PAS_MEM_SETUP, 3, pasId, carveBase, span, 0, qcom_scm_args(3, 0, 0, 0));
        klog_str(&g_Log, "s MEM_SETUP("); klog_u32(&g_Log, pasId);
        klog_str(&g_Log, ") x0="); klog_hex32(&g_Log, (uint32_t)r.x0);
        klog_str(&g_Log, " x1="); klog_hex32(&g_Log, (uint32_t)r.x1); klog_nl(&g_Log);
        ckpt("pas_mem_setup_ret", (uint32_t)r.x0, (uint32_t)r.x1);
        if (r.x0 != 0 || r.x1 != 0) return -47;
    }
    if (outInfo) *outInfo = mi;
    return 0;
}

static int pas_write_segments(const WCHAR *imgName, uint64_t carveBase, uint32_t carveSz) {
    /* Re-parse mdt for phdr details */
    HANDLE fh = fw_open_name(imgName, 0, TRUE);
    if (!fh) return -50;
    uint8_t *tmp = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 65536U, ADSP_POOL_TAG);
    if (!tmp) { ZwClose(fh); return -51; }
    uint32_t got = 0;
    read_entire_file(fh, tmp, 65536U, &got);
    ZwClose(fh);
    MDT_INFO mi;
    if (parse_mdt_info(tmp, got, &mi) != 0) { ExFreePoolWithTag(tmp, ADSP_POOL_TAG); return -52; }
    ExFreePoolWithTag(tmp, ADSP_POOL_TAG);

    uint8_t *bounce = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 262144U, ADSP_POOL_TAG);
    if (!bounce) return -53;

    ckpt("carve_map_wc", (uint32_t)carveBase, carveSz);
    volatile uint8_t *carve = map_wc(carveBase, carveSz);
    if (!carve) { ExFreePoolWithTag(bounce, ADSP_POOL_TAG); return -54; }
    ckpt("carve_mapped", (uint32_t)carveBase, 0);

    int rc = 0;
    unsigned loaded = 0;
    for (uint32_t i = 0; i < mi.phnum && rc == 0; i++) {
        if (!(mi.seg[i].flags & 0x40000000U)) continue;
        uint32_t pa = mi.seg[i].pa, fs = mi.seg[i].fs, ms = mi.seg[i].ms;
        uint64_t at = mi.relocatable ? ((uint64_t)pa - mi.minPa) : ((uint64_t)pa - carveBase);
        if ((uint64_t)pa < (mi.relocatable ? mi.minPa : carveBase) || at + ms > carveSz) {
            rc = -55; break;
        }
        if ((loaded & 3U) == 0U || ms >= 0x100000U) {
            ckpt("seg_begin", i, (uint32_t)(carveBase + at));
        }
        volatile uint8_t *dst = carve + (uint32_t)at;
        if (fs > 0U) {
            uint32_t sIdx = i;
            HANDLE sh = fw_open_name(imgName, sIdx, FALSE);
            if (!sh) { rc = -56; ckpt("seg_open_b_FAIL", i, sIdx); break; }
            uint32_t done = 0;
            IO_STATUS_BLOCK isb;
            while (done < fs && rc == 0) {
                uint32_t chunk = fs - done; if (chunk > 262144U) chunk = 262144U;
                LARGE_INTEGER roff; roff.QuadPart = (LONGLONG)done;
                NTSTATUS rst = ZwReadFile(sh, NULL, NULL, NULL, &isb, bounce, chunk, &roff, NULL);
                if (!NT_SUCCESS(rst) || isb.Information == 0U) { rc = -57; break; }
                uint32_t n = (uint32_t)isb.Information;
                for (uint32_t k = 0; k < n; k++) dst[done + k] = bounce[k];
                done += n;
            }
            ZwClose(sh);
            if (rc != 0 || done != fs) { if (!rc) rc = -58; break; }
        }
        if (ms > fs) {
            for (uint32_t k = fs; k < ms; k++) dst[k] = 0;
        }
        dsb_sy();
        loaded++;
    }
    dsb_sy();
    ckpt("carve_write_done", loaded, (uint32_t)carveBase);
    /* readback check of first loaded segment's first word (after unmap via clean map? do before unmap) */
    uint32_t firstVal = 0;
    for (uint32_t i = 0; i < mi.phnum; i++) {
        if (mi.seg[i].flags & 0x40000000U) {
            uint64_t at = mi.relocatable ? ((uint64_t)mi.seg[i].pa - mi.minPa) : ((uint64_t)mi.seg[i].pa - carveBase);
            firstVal = rd32(carve, (uint32_t)at);
            break;
        }
    }
    klog_str(&g_Log, "s carve first word="); klog_hex32(&g_Log, firstVal); klog_nl(&g_Log);
    MmUnmapIoSpace((PVOID)carve, carveSz);
    ExFreePoolWithTag(bounce, ADSP_POOL_TAG);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Stage 9 / 10 helpers                                                */
/* ------------------------------------------------------------------ */
static BOOLEAN service_smp2p_ack_once(uint32_t *slaveValOut) {
    volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
    *slaveValOut = 0xFFFFFFFFU;
    if (!smem) return FALSE;
    BOOLEAN kicked = FALSE;
    uint32_t inOff = 0, inSz = 0, outOff = 0, outSz = 0;
    if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_IN, &inOff, &inSz) &&
        smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_OUT, &outOff, &outSz) &&
        inSz >= 20U && outSz >= 20U &&
        rd32(smem, inOff) == SMP2P_MAGIC && rd32(smem, outOff) == SMP2P_MAGIC) {
        uint32_t inVer = rd32(smem, inOff + 4U), outVer = rd32(smem, outOff + 4U);
        uint32_t inFlags = rd32(smem, inOff + 16U), outFlags = rd32(smem, outOff + 16U);
        if ((inVer & 0xFFU) == 1U && ((outVer >> 8) & 1U)) {
            uint32_t feats = ((outVer >> 8) & (inVer >> 8));
            if (feats != ((outVer >> 8) & 0xFFU)) {
                wr32(smem, outOff + 4U, (outVer & 0xFFU) | (feats << 8));
                kicked = TRUE;
            }
            if (feats & 1U) {
                uint32_t inRestart = (inFlags & 1U) ? 1U : 0U;
                outFlags = rd32(smem, outOff + 16U);
                uint32_t outAck = (outFlags >> 1) & 1U;
                if (inRestart != outAck) {
                    outFlags = inRestart ? (outFlags | 2U) : (outFlags & ~2U);
                    wr32(smem, outOff + 16U, outFlags);
                    kicked = TRUE;
                }
            }
        }
        dmb_sy();
        int idx = smp2p_find_named(smem, inOff, inSz, "slave-kernel");
        if (idx >= 0) {
            uint32_t vo = inOff + 20U + (uint32_t)idx * 20U + 16U;
            if (vo + 4U <= inOff + inSz) *slaveValOut = rd32(smem, vo);
        }
    }
    MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
    if (kicked) kick_ipcc(IPCC_ID_ADSP_SMP2P);
    return kicked;
}

static void fill_status(ADSP_STATUS_OUT *st) {
    uint32_t savedStage = g_CurStage;
    g_CurStage = 98;
    memset(st, 0, sizeof *st);
    st->magic = ADSP_STATUS_MAGIC;
    st->done_mask = g_DoneMask;
    st->meta_dtb_loaded = g_MetaDtbVa ? 1U : 0U;
    st->meta_adsp_loaded = g_MetaAdspVa ? 1U : 0U;

    ckpt("st_enter", 0, 0);
    volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
    if (smem) {
        ckpt("st_smem_mapped", 1, 0);
        uint32_t toc = SZ_SMEM - SZ_SMEM_TOC;
        uint32_t m0 = rd32(smem, toc);
        ckpt("st_toc_word0", m0, toc);
        uint32_t v1 = rd32(smem, toc + 4U);
        uint32_t cnt = rd32(smem, toc + 8U);
        ckpt("st_toc_ver_cnt", v1, cnt);
        st->smem_toc_ok = (m0 == TOC_MAGIC) ? 1U : 0U;

        uint32_t poff = 0, psz = 0, cl = 8;
        BOOLEAN pfound = smem_part_find(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, &poff, &psz, &cl);
        ckpt("st_part_find_done", pfound ? 1U : 0U, poff);
        ckpt("st_part_sz_cl", psz, cl);

        uint32_t off = 0, sz = 0;
        ckpt("st_i429_pre", 0, 0);
        st->item429_found = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_OUT, &off, &sz) ? 1U : 0U;
        ckpt("st_i429_post", off, sz);

        ckpt("st_i443_pre", 0, 0);
        st->item443_found = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_SMP2P_IN, &off, &sz) ? 1U : 0U;
        ckpt("st_i443_post", off, sz);
        st->slave_kernel_val = 0xFFFFFFFFU;
        if (st->item443_found) {
            ckpt("st_named_pre", off, sz);
            int idx = smp2p_find_named(smem, off, sz, "slave-kernel");
            ckpt("st_named_post", (uint32_t)idx, 0);
            if (idx >= 0) st->slave_kernel_val = rd32(smem, off + 20U + (uint32_t)idx * 20U + 16U);
            ckpt("st_sv_read", st->slave_kernel_val, 0);
        }

        ckpt("st_i478_pre", 0, 0);
        st->item478_found = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_DESC, &off, &sz) ? 1U : 0U;
        ckpt("st_i478_post", off, sz);

        ckpt("st_i479_pre", 0, 0);
        st->item479_found = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_FIFO_0, &off, &sz) ? 1U : 0U;
        ckpt("st_i479_post", off, sz);

        ckpt("st_i480_pre", 0, 0);
        st->item480_found = smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_FIFO_1, &off, &sz) ? 1U : 0U;
        ckpt("st_i480_post", off, sz);
        st->item480_size = st->item480_found ? sz : 0U;

        ckpt("st_anypart_pre", 0, 0);
        st->crash_found = smem_find_any_part(smem, SMEM_SMP2P_CRASH, &off, &sz) ? 1U : 0U;
        ckpt("st_anypart_post", off, sz);

        ckpt("st_before_unmap", 0, 0);
        MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
        ckpt("st_done", 0, 0);
    } else {
        ckpt("st_smem_map_failed", 0, 0);
    }
    g_CurStage = savedStage;
}

static void log_crash_text(void) {
    volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
    if (!smem) return;
    uint32_t off = 0, sz = 0;
    if (smem_find_any_part(smem, SMEM_SMP2P_CRASH, &off, &sz)) {
        klog_str(&g_Log, "s11 crash(423) text: ");
        for (uint32_t i = 0; i < sz && i < 240U; i++) {
            char c = (char)smem[off + i];
            if (!c) break;
            klog_char(&g_Log, (c >= 32 && c < 127) ? c : '.');
        }
        klog_nl(&g_Log);
    } else {
        klog_str(&g_Log, "s11 no crash item 423\r\n");
    }
    MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
}

static void free_metas(void) {
    glink_free_host();
    if (g_MetaDtbVa) { MmFreeContiguousMemorySpecifyCache(g_MetaDtbVa, g_MetaDtbSz, MmCached); g_MetaDtbVa = NULL; g_MetaDtbSz = 0; }
    if (g_MetaAdspVa) { MmFreeContiguousMemorySpecifyCache(g_MetaAdspVa, g_MetaAdspSz, MmCached); g_MetaAdspVa = NULL; g_MetaAdspSz = 0; }
}

static int stage12_qmp_probe(void) {
    ckpt("s12_enter", 0, 0);
    volatile uint8_t *qmp = map_io(PA_QMP_BASE, SZ_QMP);
    if (!qmp) { ckpt("s12_map_fail", 0, 0); return -12; }
    ckpt("s12_mapped", 0, 0);
    uint32_t magic = rd32(qmp, 0U);
    ckpt("s12_magic", magic, 0);
    uint32_t ver = rd32(qmp, 4U);
    ckpt("s12_ver", ver, 0);
    uint32_t ml = rd32(qmp, QD_MCORE_LINK);
    uint32_t mla = rd32(qmp, QD_MCORE_LINK_ACK);
    ckpt("s12_links", ml, mla);
    uint32_t mc = rd32(qmp, QD_MCORE_CH);
    uint32_t mca = rd32(qmp, QD_MCORE_CH_ACK);
    ckpt("s12_ch", mc, mca);
    uint32_t box = rd32(qmp, QD_MCORE_OFFSET);
    ckpt("s12_boxoff", box, 0);
    if ((box & 3U) == 0U && box >= 0x3CU && box + 4U <= 0x400U) {
        uint32_t bw = rd32(qmp, box);
        ckpt("s12_boxword", bw, box);
    }
    for (uint32_t w = 0; w < 16U; w++) {
        log_hex("s12 w[", w);
        klog_str(&g_Log, "] = ");
        klog_hex32(&g_Log, rd32(qmp, w * 4U));
        klog_nl(&g_Log);
    }
    klog_flush(&g_Log, g_LogPath);
    MmUnmapIoSpace((PVOID)qmp, SZ_QMP);
    ckpt("s12_done", magic, box);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Stage dispatcher                                                    */
/* ------------------------------------------------------------------ */
/* Stage 13: pure read-only inspection of APPS<->ADSP SMEM partition (never touches other partitions) */
static int stage13_glink_smem_inspect(void) {
    volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
    if (!smem) return -130;
    uint32_t poff = 0, psz = 0, cl = 8;
    if (!smem_part_find(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, &poff, &psz, &cl)) {
        MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
        return -131;
    }
    uint32_t end = rd32(smem, poff + 12U);
    if (end > psz) end = psz;
    uint32_t at = 32U, items = 0;
    while (at < end && at + 16U <= psz && items < 40U) {
        uint32_t w0 = rd32(smem, poff + at), bytes = rd32(smem, poff + at + 4U), pads = rd32(smem, poff + at + 8U);
        if ((w0 & 0xFFFFU) != SMEM_CANARY) break;
        if ((uint64_t)at + 16U + (pads >> 16) + bytes > end) break;
        klog_str(&g_Log, "gl item id="); klog_u32(&g_Log, (w0 >> 16));
        klog_str(&g_Log, " off="); klog_hex32(&g_Log, poff + at + 16U + (pads >> 16));
        klog_str(&g_Log, " sz="); klog_hex32(&g_Log, bytes - (pads & 0xFFFFU)); klog_nl(&g_Log);
        at += 16U + (pads >> 16) + bytes;
        items++;
    }
    klog_str(&g_Log, "gl uncached total="); klog_u32(&g_Log, items); klog_nl(&g_Log);

    uint32_t dOff = 0, dSz = 0;
    if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_DESC, &dOff, &dSz) && dSz >= 32U) {
        for (uint32_t w = 0; w < 8U; w++) {
            klog_str(&g_Log, "gl desc d["); klog_u32(&g_Log, w); klog_str(&g_Log, "]="); klog_hex32(&g_Log, rd32(smem, dOff + w * 4U)); klog_nl(&g_Log);
        }
    } else {
        klog_str(&g_Log, "gl desc 478 not found\r\n");
    }
    uint32_t tOff = 0, tSz = 0;
    if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_FIFO_0, &tOff, &tSz) && tSz >= 32U) {
        klog_str(&g_Log, "gl 479 sz="); klog_hex32(&g_Log, tSz); klog_nl(&g_Log);
        for (uint32_t w = 0; w < 6U; w++) log_hex("gl 479 w=", rd32(smem, tOff + w * 4U));
    }
    uint32_t rOff = 0, rSz = 0;
    if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_FIFO_1, &rOff, &rSz) && rSz >= 32U) {
        klog_str(&g_Log, "gl 480 FOUND sz="); klog_hex32(&g_Log, rSz); klog_nl(&g_Log);
        for (uint32_t w = 0; w < 6U; w++) log_hex("gl 480 w=", rd32(smem, rOff + w * 4U));
    } else {
        klog_str(&g_Log, "gl 480 not found in APPS<->ADSP\r\n");
    }
    klog_flush(&g_Log, g_LogPath);
    MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
    return 0;
}

/* ------------------------------------------------------------------ */
/* M2: GLINK transport (UniXNU QcomGlink.c state machine) + GPR query  */
/* ------------------------------------------------------------------ */
static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void glink_kick_cb(void *ctx) {
    (void)ctx;
    kick_ipcc(IPCC_ID_ADSP_GLINK);
}

static void glink_state_cb(void *ctx, QcomGlinkChannel *c, int up) {
    (void)ctx;
    klog_str(&g_Log, "glink state ");
    klog_str(&g_Log, c ? c->name : "?");
    klog_str(&g_Log, up ? " UP" : " DOWN");
    if (c) {
        klog_str(&g_Log, " lcid="); klog_u32(&g_Log, c->lcid);
        klog_str(&g_Log, " rcid="); klog_u32(&g_Log, c->rcid);
    }
    klog_nl(&g_Log);
}

/* Receive callback: non-blocking only. Copies/records into static memory; NEVER sleeps or does I/O. */
static void glink_receive_cb(void *ctx, QcomGlinkChannel *c, const uint8_t *data, uint32_t length) {
    (void)ctx;
    if (!c || !data) return;
    if (c == g_GlinkPmic) {
        g_PmicRxCount++;
        return;
    }
    if (c != g_GlinkAdsp) return;
    GPR_RX_REC rec;
    rec.len = length; rec.opcode = 0; rec.token = 0;
    for (uint32_t i = 0; i < 8U; i++) rec.w[i] = 0;
    if (length >= GPR_HDR_LEN) {
        rec.token = le32(data + 16U);
        rec.opcode = le32(data + 20U);
        uint32_t plen = length - GPR_HDR_LEN;
        for (uint32_t i = 0; i < 8U; i++)
            if ((i + 1U) * 4U <= plen) rec.w[i] = le32(data + GPR_HDR_LEN + i * 4U);
    }
    uint32_t idx = g_GprRxCount++;
    if (idx < GPR_RX_RECS) g_GprRx[idx] = rec;
    if (rec.opcode == GPR_APM_CMD_RSP_GET_SPF_STATE || rec.opcode == GPR_IBASIC_RSP_RESULT) {
        g_GprRspValid = 1U;
        g_GprRspOpcode = rec.opcode;
        g_GprRspToken = rec.token;
        g_GprRspLen = rec.len;
        for (uint32_t i = 0; i < 8U; i++) g_GprRspW[i] = rec.w[i];
    }
}

static uint32_t glink_remote_intent_count(QcomGlinkChannel *c) {
    uint32_t n = 0;
    if (c) for (uint32_t k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; k++) if (c->remote[k].valid) n++;
    return n;
}

static void glink_log_state(const char *tag) {
    klog_str(&g_Log, tag);
    klog_str(&g_Log, " ver="); klog_u32(&g_Log, g_Glink.version_sent);
    klog_char(&g_Log, '/'); klog_u32(&g_Log, g_Glink.version_agreed);
    klog_str(&g_Log, " brk="); klog_u32(&g_Log, g_Glink.broken);
    klog_str(&g_Log, " rxmsg="); klog_u32(&g_Log, g_Glink.rx_messages);
    klog_str(&g_Log, " txmsg="); klog_u32(&g_Log, g_Glink.tx_messages);
    klog_str(&g_Log, " rxdata="); klog_u32(&g_Log, g_Glink.rx_data);
    klog_str(&g_Log, " unk="); klog_u32(&g_Log, g_Glink.unknown_opens);
    klog_str(&g_Log, " drop="); klog_u32(&g_Log, g_Glink.dropped);
    klog_nl(&g_Log);
    klog_str(&g_Log, tag);
    klog_str(&g_Log, " fifo d0="); klog_hex32(&g_Log, *g_Glink.tx.tail);
    klog_str(&g_Log, " d1="); klog_hex32(&g_Log, *g_Glink.tx.head);
    klog_str(&g_Log, " d2="); klog_hex32(&g_Log, *g_Glink.rx.tail);
    klog_str(&g_Log, " d3="); klog_hex32(&g_Log, *g_Glink.rx.head);
    klog_str(&g_Log, " feats="); klog_hex32(&g_Log, g_Glink.features);
    klog_str(&g_Log, " nextlcid="); klog_u32(&g_Log, g_Glink.next_lcid);
    klog_nl(&g_Log);
    if (g_Glink.unknown_names[0]) {
        klog_str(&g_Log, tag); klog_str(&g_Log, " unknown=["); klog_str(&g_Log, g_Glink.unknown_names);
        klog_str(&g_Log, "] last="); klog_str(&g_Log, g_Glink.last_unknown); klog_nl(&g_Log);
    }
    if (g_GlinkPmic) {
        QcomGlinkChannel *c = g_GlinkPmic;
        klog_str(&g_Log, tag); klog_str(&g_Log, " pmic sent="); klog_u32(&g_Log, c->open_sent);
        klog_str(&g_Log, " ack="); klog_u32(&g_Log, c->open_acked);
        klog_str(&g_Log, " rem="); klog_u32(&g_Log, c->remote_open);
        klog_str(&g_Log, " up="); klog_u32(&g_Log, c->up);
        klog_str(&g_Log, " lcid="); klog_u32(&g_Log, c->lcid);
        klog_str(&g_Log, " rcid="); klog_u32(&g_Log, c->rcid);
        klog_str(&g_Log, " rint="); klog_u32(&g_Log, glink_remote_intent_count(c));
        klog_str(&g_Log, " prx="); klog_u32(&g_Log, g_PmicRxCount);
        klog_nl(&g_Log);
    }
    if (g_GlinkAdsp) {
        QcomGlinkChannel *c = g_GlinkAdsp;
        klog_str(&g_Log, tag); klog_str(&g_Log, " adsp sent="); klog_u32(&g_Log, c->open_sent);
        klog_str(&g_Log, " ack="); klog_u32(&g_Log, c->open_acked);
        klog_str(&g_Log, " rem="); klog_u32(&g_Log, c->remote_open);
        klog_str(&g_Log, " up="); klog_u32(&g_Log, c->up);
        klog_str(&g_Log, " lcid="); klog_u32(&g_Log, c->lcid);
        klog_str(&g_Log, " rcid="); klog_u32(&g_Log, c->rcid);
        klog_str(&g_Log, " rint="); klog_u32(&g_Log, glink_remote_intent_count(c));
        klog_str(&g_Log, " grx="); klog_u32(&g_Log, g_GprRxCount);
        klog_str(&g_Log, " pend="); klog_u32(&g_Log, g_GprPending);
        klog_nl(&g_Log);
    }
}

static void glink_free_host(void) {
    g_GlinkInited = 0;
    g_GlinkPmic = NULL;
    g_GlinkAdsp = NULL;
    g_GprRxCount = 0; g_GprRspValid = 0; g_GprRspOpcode = 0; g_GprRspToken = 0; g_GprRspLen = 0;
    g_PmicRxCount = 0; g_GprPending = 0; g_GprNextToken = GPR_FIRST_TOKEN; g_GprSentToken = 0;
    for (uint32_t i = 0; i < 8U; i++) g_GprRspW[i] = 0;
    for (uint32_t i = 0; i < GPR_RX_RECS; i++) { g_GprRx[i].len = 0; g_GprRx[i].opcode = 0; g_GprRx[i].token = 0; for (uint32_t k = 0; k < 8U; k++) g_GprRx[i].w[k] = 0; }
    if (g_GlinkSmem) { MmUnmapIoSpace((PVOID)g_GlinkSmem, SZ_SMEM); g_GlinkSmem = NULL; }
    for (uint32_t i = 0; i < sizeof(g_Glink); i++) ((uint8_t *)&g_Glink)[i] = 0;
}

/* Stage 14: GLINK init (items 478/479/480) + register ONLY the passive PMIC_RTR_ADSP_APPS channel. */
static int stage14_glink_pmic(void) {
    if (!g_GlinkInited) {
        if (!g_GlinkSmem) {
            g_GlinkSmem = map_io(PA_SMEM_BASE, SZ_SMEM);
            if (!g_GlinkSmem) return -1410;
        }
        volatile uint8_t *smem = g_GlinkSmem;
        uint32_t poff = 0, psz = 0, cl = 8;
        if (!smem_part_find(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, &poff, &psz, &cl)) return -1411;
        /* ADSP-alive check: SMP2P item 443 "slave-kernel" has kReady (0x2). */
        uint32_t iOff = 0, iSz = 0;
        if (!smem_find_in_part(smem, poff, psz, cl, SMEM_SMP2P_IN, &iOff, &iSz)) return -1412;
        int svIdx = smp2p_find_named(smem, iOff, iSz, "slave-kernel");
        if (svIdx < 0) return -1413;
        uint32_t sv = rd32(smem, iOff + 20U + (uint32_t)svIdx * 20U + 16U);
        if (!(sv & 0x2U)) return -1414;
        uint32_t dOff = 0, dSz = 0, tOff = 0, tSz = 0, rOff = 0, rSz = 0;
        if (!smem_find_in_part(smem, poff, psz, cl, SMEM_GLINK_DESC, &dOff, &dSz) || dSz < 16U) return -1415;
        if (!smem_find_in_part(smem, poff, psz, cl, SMEM_GLINK_FIFO_0, &tOff, &tSz) || tSz < 1024U) return -1416;
        if (!smem_find_in_part(smem, poff, psz, cl, SMEM_GLINK_FIFO_1, &rOff, &rSz) || rSz < 1024U) return -1417;
        klog_str(&g_Log, "s14 init sv="); klog_hex32(&g_Log, sv);
        klog_str(&g_Log, " desc="); klog_hex32(&g_Log, dOff);
        klog_str(&g_Log, " tx="); klog_hex32(&g_Log, tOff); klog_str(&g_Log, "/"); klog_hex32(&g_Log, tSz);
        klog_str(&g_Log, " rx="); klog_hex32(&g_Log, rOff); klog_str(&g_Log, "/"); klog_hex32(&g_Log, rSz);
        klog_nl(&g_Log);
        klog_str(&g_Log, "s14 pre d0..3=");
        for (uint32_t i = 0; i < 4U; i++) { klog_hex32(&g_Log, rd32(smem, dOff + i * 4U)); klog_char(&g_Log, ' '); }
        klog_nl(&g_Log);
        QcomGlinkFifo tx, rx;
        tx.tail = (volatile uint32_t *)(smem + dOff + 0U);
        tx.head = (volatile uint32_t *)(smem + dOff + 4U);
        tx.data = smem + tOff; tx.length = tSz;
        rx.tail = (volatile uint32_t *)(smem + dOff + 8U);
        rx.head = (volatile uint32_t *)(smem + dOff + 12U);
        rx.data = smem + rOff; rx.length = rSz;
        g_GprRxCount = 0; g_GprRspValid = 0; g_GprPending = 0; g_PmicRxCount = 0;
        g_GprNextToken = GPR_FIRST_TOKEN; g_GprSentToken = 0;
        qcom_glink_init(&g_Glink, tx, rx, glink_kick_cb, NULL);
        QcomGlinkClient client;
        client.state = glink_state_cb;
        client.receive = glink_receive_cb;
        g_GlinkPmic = qcom_glink_channel(&g_Glink, "PMIC_RTR_ADSP_APPS",
                                         GLINK_PMIC_INTENT_SIZE, GLINK_PMIC_INTENT_COUNT,
                                         g_PmicIntentBuf, &client, NULL, 0);
        if (!g_GlinkPmic) return -1418;
        g_GlinkInited = 1;
        ckpt("s14_glink_inited", g_GlinkPmic->lcid, dOff);
    }
    uint32_t waits = 0, spins = 0, handled = 0;
    int pollErr = 0;
    while (waits < 800U && spins < 20000U) {
        int n = qcom_glink_poll(&g_Glink);
        if (n < 0) { pollErr = n; break; }
        if (n > 0) { handled += (uint32_t)n; spins++; }
        if (g_GlinkPmic->up && glink_remote_intent_count(g_GlinkPmic) > 0U) break;
        if (n == 0) { sleep_ms(5U); waits++; }
    }
    klog_str(&g_Log, "s14 pump waits="); klog_u32(&g_Log, waits);
    klog_str(&g_Log, " handled="); klog_u32(&g_Log, handled);
    klog_str(&g_Log, " err="); klog_i32(&g_Log, pollErr);
    klog_nl(&g_Log);
    glink_log_state("s14");
    klog_flush(&g_Log, g_LogPath);
    if (pollErr) return -1421;
    if (!g_GlinkPmic->up) return -1422;
    if (glink_remote_intent_count(g_GlinkPmic) == 0U) return -1423;
    return 0;
}

/* Stage 15: only after PMIC_RTR is READY, register and actively open adsp_apps (initiator=1). */
static uint32_t glink_rx_byte_at(uint32_t off) {
    if (!g_Glink.rx.data || off >= g_Glink.rx.length) return 0U;
    return ((const volatile uint8_t *)g_Glink.rx.data)[off];
}

/* Scan the RX FIFO ring bytes already consumed for an OPEN frame naming `name`; returns its rcid. */
static uint32_t glink_scan_rx_open(const char *name) {
    if (!g_Glink.rx.data) return 0U;
    uint32_t nlen = 0;
    while (name[nlen] && nlen < QCOM_GLINK_NAME - 1U) nlen++;
    if (!nlen) return 0U;
    uint32_t lim = g_Glink.rx.length;
    for (uint32_t o = 0; o + 8U + nlen + 1U <= lim; o += 4U) {
        if (glink_rx_byte_at(o) != 0x02U || glink_rx_byte_at(o + 1U) != 0x00U) continue;  /* cmd = OPEN */
        uint32_t n = glink_rx_byte_at(o + 4U) | (glink_rx_byte_at(o + 5U) << 8);
        if (n != nlen && n != nlen + 1U) continue;
        uint32_t same = 1;
        for (uint32_t k = 0; k < nlen; k++) if (glink_rx_byte_at(o + 8U + k) != (uint8_t)name[k]) { same = 0; break; }
        if (!same) continue;
        uint32_t rcid = glink_rx_byte_at(o + 2U) | (glink_rx_byte_at(o + 3U) << 8);
        if (rcid != 0U) return rcid;
    }
    return 0U;
}

static int stage15_glink_adsp_apps(void) {
    if (!g_GlinkInited || !g_GlinkPmic) return -1500;
    if (!g_GlinkPmic->up) return -1501;
    if (glink_remote_intent_count(g_GlinkPmic) == 0U) return -1502;
    if (!g_GlinkAdsp) {
        QcomGlinkClient client;
        client.state = glink_state_cb;
        client.receive = glink_receive_cb;
        g_GlinkAdsp = qcom_glink_channel(&g_Glink, "adsp_apps",
                                         GLINK_ADSP_INTENT_SIZE, GLINK_ADSP_INTENT_COUNT,
                                         g_AdspIntentBuf, &client, NULL, 1);
        if (!g_GlinkAdsp) return -1503;
        ckpt("s15_adsp_channel_reg", g_GlinkAdsp->lcid, 0);
    }
    if (!g_GlinkAdsp->remote_open) {
        /* The ADSP already announced its adsp_apps side right after boot (it was recorded while
           only PMIC was registered, or is still in the RX ring). Finish that remote-initiated
           open now that PMIC is READY. */
        uint32_t rcid = qcom_glink_unknown_rcid(&g_Glink, "adsp_apps");
        const char *src = "table";
        if (rcid == 0U) { rcid = glink_scan_rx_open("adsp_apps"); src = "scan"; }
        if (rcid != 0U) {
            int ar = qcom_glink_ack_late_open(&g_Glink, g_GlinkAdsp, rcid);
            klog_str(&g_Log, "s15 late ack adsp_apps rcid="); klog_u32(&g_Log, rcid);
            klog_str(&g_Log, " src="); klog_str(&g_Log, src);
            klog_str(&g_Log, " rc="); klog_i32(&g_Log, ar); klog_nl(&g_Log);
        }
    }
    uint32_t waits = 0, spins = 0, handled = 0;
    int pollErr = 0;
    while (waits < 800U && spins < 20000U) {
        int n = qcom_glink_poll(&g_Glink);
        if (n < 0) { pollErr = n; break; }
        if (n > 0) { handled += (uint32_t)n; spins++; }
        if (g_GlinkAdsp->up) break;
        if (n == 0) { sleep_ms(5U); waits++; }
    }
    klog_str(&g_Log, "s15 pump waits="); klog_u32(&g_Log, waits);
    klog_str(&g_Log, " handled="); klog_u32(&g_Log, handled);
    klog_str(&g_Log, " err="); klog_i32(&g_Log, pollErr);
    klog_nl(&g_Log);
    glink_log_state("s15");
    klog_flush(&g_Log, g_LogPath);
    if (pollErr) return -1521;
    return g_GlinkAdsp->up ? 0 : -1522;
}

/* Stage 16: GPR pure query APM_CMD_GET_SPF_STATE on adsp_apps; wait for the firmware reply. */
static int stage16_gpr_get_spf_state(void) {
    if (!g_GlinkInited || !g_GlinkAdsp) return -1600;
    if (!g_GlinkAdsp->up) return -1601;
    uint32_t waits = 0, spins = 0, handled = 0, sent = 0;
    int pollErr = 0;
    while (waits < 600U && spins < 20000U) {
        int n = qcom_glink_poll(&g_Glink);
        if (n < 0) { pollErr = n; break; }
        if (n > 0) { handled += (uint32_t)n; spins++; }
        if (g_GprRspValid) break;
        if (!g_GprPending) {
            uint8_t pkt[GPR_HDR_LEN];
            for (uint32_t i = 0; i < GPR_HDR_LEN; i++) pkt[i] = 0;
            put32le(pkt + 0, (6U << 4) | (((uint32_t)GPR_HDR_LEN & 0xFFFFFFU) << 8));
            pkt[4] = 2U;  /* dest_domain = ADSP */
            pkt[5] = 3U;  /* src_domain  = APPS */
            put32le(pkt + 8, GPR_APPS_SRC_PORT);
            put32le(pkt + 12, GPR_APM_PORT);
            uint32_t tok = g_GprNextToken++;
            put32le(pkt + 16, tok);
            put32le(pkt + 20, GPR_APM_CMD_GET_SPF_STATE);
            int sr = qcom_glink_send(&g_Glink, g_GlinkAdsp, pkt, GPR_HDR_LEN);
            if (sr == QcomGlinkOk) {
                g_GprPending = 1U; g_GprSentToken = tok; sent++;
                klog_str(&g_Log, "s16 GPR sent tok="); klog_hex32(&g_Log, tok); klog_nl(&g_Log);
            } else if (sr != QcomGlinkAgain) {
                klog_str(&g_Log, "s16 send fail rc="); klog_i32(&g_Log, sr); klog_nl(&g_Log);
            }
        }
        if (g_GprRspValid) break;
        if (n == 0) { sleep_ms(5U); waits++; }
    }
    klog_str(&g_Log, "s16 pump waits="); klog_u32(&g_Log, waits);
    klog_str(&g_Log, " handled="); klog_u32(&g_Log, handled);
    klog_str(&g_Log, " sent="); klog_u32(&g_Log, sent);
    klog_str(&g_Log, " err="); klog_i32(&g_Log, pollErr);
    klog_nl(&g_Log);
    uint32_t nrec = g_GprRxCount < GPR_RX_RECS ? g_GprRxCount : GPR_RX_RECS;
    for (uint32_t i = 0; i < nrec; i++) {
        GPR_RX_REC *r = &g_GprRx[i];
        klog_str(&g_Log, "s16 rx["); klog_u32(&g_Log, i);
        klog_str(&g_Log, "] len="); klog_u32(&g_Log, r->len);
        klog_str(&g_Log, " tok="); klog_hex32(&g_Log, r->token);
        klog_str(&g_Log, " op="); klog_hex32(&g_Log, r->opcode);
        klog_str(&g_Log, " w=");
        for (uint32_t k = 0; k < 8U; k++) { klog_hex32(&g_Log, r->w[k]); klog_char(&g_Log, ' '); }
        klog_nl(&g_Log);
    }
    if (g_GprRspValid) {
        klog_str(&g_Log, "s16 rsp op="); klog_hex32(&g_Log, g_GprRspOpcode);
        klog_str(&g_Log, " tok="); klog_hex32(&g_Log, g_GprRspToken);
        klog_str(&g_Log, " senttok="); klog_hex32(&g_Log, g_GprSentToken);
        klog_str(&g_Log, " len="); klog_u32(&g_Log, g_GprRspLen);
        klog_str(&g_Log, " state/status="); klog_hex32(&g_Log, g_GprRspW[0]);
        klog_nl(&g_Log);
    }
    glink_log_state("s16");
    klog_flush(&g_Log, g_LogPath);
    g_GprPending = 0U;
    if (pollErr) return -1621;
    if (!g_GprRspValid) return -1622;
    return 0;
}

static int run_stage(uint32_t stage, ADSP_STAGE_OUT *out) {
    g_CurStage = stage;
    g_LastScmX0 = 0; g_LastScmX1 = 0;
    if (g_Log.len > 14000U) {
        klog_reset(&g_Log);
        klog_str(&g_Log, "[log rotated; doneMask="); klog_hex32(&g_Log, g_DoneMask); klog_str(&g_Log, "]\r\n");
        klog_flush(&g_Log, g_LogPath);
    }
    ckpt("stage_enter", stage, g_DoneMask);
    int rc = 0;
    uint32_t extra0 = 0, extra1 = 0;

    switch (stage) {
    case 0: /* reset host-side bookkeeping only (never touches ADSP HW) */
        free_metas();
        g_DoneMask = 0;
        ckpt("stage0_reset_host_state", 0, 0);
        rc = 0;
        break;

    case 1: /* SMP2P 429 + kick */
        rc = stage1_smp2p();
        if (rc == 0) g_DoneMask |= (1U << 1);
        break;

    case 2: /* AOSS QMP load_state=on */
        if (!(g_DoneMask & (1U << 1))) { rc = -9001; break; }
        rc = stage2_qmp();
        if (rc == 0) g_DoneMask |= (1U << 2);
        break;

    case 3: /* RPMh votes lcx/lmx/xo */
        if (!(g_DoneMask & (1U << 2))) { rc = -9002; break; }
        rc = stage3_rpmh();
        if (rc == 0) g_DoneMask |= (1U << 3);
        break;

    case 4: { /* PAS 36 INIT_IMAGE + MEM_SETUP (no segment write, no AUTH) */
        if ((g_DoneMask & ((1U << 2) | (1U << 3))) != ((1U << 2) | (1U << 3))) { rc = -9003; break; }
        rc = pas_init_and_setup(L"adsp_dtb", PAS_ID_ADSP_DTB, PA_ADSP_DTB_BASE, SZ_ADSP_DTB_REGION,
                                &g_MetaDtbVa, &g_MetaDtbSz, &g_MetaDtbBytes, NULL);
        if (rc == 0) g_DoneMask |= (1U << 4);
        break;
    }

    case 5: /* PAS 36 write segments to carveout (no AUTH) */
        if (!(g_DoneMask & (1U << 4))) { rc = -9004; break; }
        rc = pas_write_segments(L"adsp_dtb", PA_ADSP_DTB_BASE, SZ_ADSP_DTB_REGION);
        if (rc == 0) g_DoneMask |= (1U << 5);
        break;

    case 6: { /* PAS 36 AUTH_AND_RESET (isolated!) */
        if (!(g_DoneMask & (1U << 5))) { rc = -9005; break; }
        ckpt("auth36_smc_before", PAS_ID_ADSP_DTB, 0);
        SCM_RET r = scm_pil(QCOM_SCM_PAS_AUTH_AND_RESET, 1, PAS_ID_ADSP_DTB, 0, 0, 0, qcom_scm_args(1, 0, 0, 0));
        g_LastScmX0 = r.x0; g_LastScmX1 = r.x1;
        ckpt("auth36_smc_after", (uint32_t)r.x0, (uint32_t)r.x1);
        rc = (r.x0 == 0 && r.x1 == 0) ? 0 : -61;
        if (rc == 0) g_DoneMask |= (1U << 6);
        /* NOTE: never call PAS_SHUTDOWN automatically on error */
        break;
    }

    case 7: { /* PAS 1 adsp INIT_IMAGE + MEM_SETUP */
        if (!(g_DoneMask & (1U << 6))) { rc = -9006; break; }
        rc = pas_init_and_setup(L"adsp", PAS_ID_ADSP, PA_ADSP_FW_BASE, SZ_ADSP_FW_REGION,
                                &g_MetaAdspVa, &g_MetaAdspSz, &g_MetaAdspBytes, NULL);
        if (rc == 0) g_DoneMask |= (1U << 7);
        break;
    }

    case 8: /* PAS 1 write segments to carveout */
        if (!(g_DoneMask & (1U << 7))) { rc = -9007; break; }
        rc = pas_write_segments(L"adsp", PA_ADSP_FW_BASE, SZ_ADSP_FW_REGION);
        if (rc == 0) g_DoneMask |= (1U << 8);
        break;

    case 9: { /* PAS 1 adsp AUTH_AND_RESET (boot ADSP!) */
        if (!(g_DoneMask & (1U << 8))) { rc = -9008; break; }
        /* DSP is halted here: zero the GLINK SMEM descriptor indices (d0..d3) so both sides
           restart the rings from 0 (same intent as UniXNU startGlink(false) before AUTH). */
        {
            volatile uint8_t *smem = map_io(PA_SMEM_BASE, SZ_SMEM);
            if (smem) {
                uint32_t dOff = 0, dSz = 0;
                if (smem_find_item(smem, SMEM_HOST_APPS, SMEM_HOST_ADSP, SMEM_GLINK_DESC, &dOff, &dSz) && dSz >= 16U) {
                    klog_str(&g_Log, "s9 glink desc pre=");
                    for (uint32_t i = 0; i < 4U; i++) { klog_hex32(&g_Log, rd32(smem, dOff + i * 4U)); klog_char(&g_Log, ' '); }
                    klog_nl(&g_Log);
                    for (uint32_t i = 0; i < 4U; i++) wr32(smem, dOff + i * 4U, 0U);
                    dmb_sy();
                    ckpt("s9_glink_idx_zeroed", dOff, 0);
                }
                MmUnmapIoSpace((PVOID)smem, SZ_SMEM);
            }
        }
        glink_free_host();  /* drop any previous M2 host state (driver-instance local) */
        ckpt("auth1_smc_before", PAS_ID_ADSP, 0);
        SCM_RET r = scm_pil(QCOM_SCM_PAS_AUTH_AND_RESET, 1, PAS_ID_ADSP, 0, 0, 0, qcom_scm_args(1, 0, 0, 0));
        g_LastScmX0 = r.x0; g_LastScmX1 = r.x1;
        ckpt("auth1_smc_after", (uint32_t)r.x0, (uint32_t)r.x1);
        rc = (r.x0 == 0 && r.x1 == 0) ? 0 : -91;
        if (rc == 0) g_DoneMask |= (1U << 9);
        break;
    }

    case 10: { /* service SMP2P (feature negotiate + restart ACK) and report slave-kernel */
        uint32_t sv = 0xFFFFFFFFU;
        BOOLEAN kicked = service_smp2p_ack_once(&sv);
        extra0 = sv;
        extra1 = kicked ? 1U : 0U;
        log_hex("s10 slave-kernel=", sv);
        rc = 0;
        break;
    }

    case 11: /* dump crash item text to log */
        log_crash_text();
        klog_flush(&g_Log, g_LogPath);
        rc = 0;
        break;

    case 12: /* pure read-only QMP probe with disk checkpoints per read */
        rc = stage12_qmp_probe();
        break;

    case 13: /* pure read-only SMEM GLINK item/descriptor inspection */
        rc = stage13_glink_smem_inspect();
        break;

    case 14: /* M2: GLINK init + register ONLY passive PMIC_RTR_ADSP_APPS */
        rc = stage14_glink_pmic();
        if (rc == 0) { g_DoneMask |= (1U << 14); extra0 = 1U; extra1 = g_GlinkPmic ? g_GlinkPmic->rcid : 0U; }
        break;

    case 15: /* M2: after PMIC READY, register + open adsp_apps (initiator=1) */
        rc = stage15_glink_adsp_apps();
        if (rc == 0) { g_DoneMask |= (1U << 15); extra0 = 1U; extra1 = g_GlinkAdsp ? g_GlinkAdsp->rcid : 0U; }
        break;

    case 16: /* M2: GPR pure query APM_CMD_GET_SPF_STATE (no port/amp config) */
        rc = stage16_gpr_get_spf_state();
        if (rc == 0) { g_DoneMask |= (1U << 16); extra0 = g_GprRspOpcode; extra1 = g_GprRspW[0]; }
        break;

    default:
        rc = -999;
        break;
    }

    ckpt("stage_exit", (uint32_t)rc, g_DoneMask);
    out->stage = stage;
    out->rc = rc;
    out->done_mask = g_DoneMask;
    out->scm_x0_lo = (uint32_t)((uint64_t)g_LastScmX0 & 0xFFFFFFFFULL);
    out->scm_x0_hi = (uint32_t)((uint64_t)g_LastScmX0 >> 32);
    out->scm_x1_lo = (uint32_t)(g_LastScmX1 & 0xFFFFFFFFULL);
    out->scm_x1_hi = (uint32_t)(g_LastScmX1 >> 32);
    out->extra0 = extra0; out->extra1 = extra1; out->extra2 = 0; out->extra3 = 0;
    return rc;
}

/* ------------------------------------------------------------------ */
/* WDM plumbing                                                        */
/* ------------------------------------------------------------------ */
static NTSTATUS AdspCreateClose(PDEVICE_OBJECT Dev, PIRP Irp) {
    (void)Dev;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS AdspDeviceControl(PDEVICE_OBJECT Dev, PIRP Irp) {
    (void)Dev;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sl->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sl->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sl->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (code == IOCTL_ADSP_GET_STATUS) {
        if (!buf || outLen < sizeof(ADSP_STATUS_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            fill_status((ADSP_STATUS_OUT *)buf);
            info = sizeof(ADSP_STATUS_OUT);
        }
    } else if (code == IOCTL_ADSP_RUN_STAGE) {
        if (!buf || inLen < 4U || outLen < sizeof(ADSP_STAGE_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&g_Busy, 0, 1) != 0) {
            st = STATUS_DEVICE_BUSY;
        } else {
            uint32_t stage = *(uint32_t *)buf;
            memset(buf, 0, sizeof(ADSP_STAGE_OUT));
            (void)run_stage(stage, (ADSP_STAGE_OUT *)buf);
            info = sizeof(ADSP_STAGE_OUT);
            __sync_lock_release(&g_Busy);
        }
    } else {
        st = STATUS_INVALID_DEVICE_REQUEST;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS AdspPassThrough(PDEVICE_OBJECT Dev, PIRP Irp) {
    ADSP_EXT *e = (ADSP_EXT *)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS AdspPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    ADSP_EXT *e = (ADSP_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = STATUS_UNSUCCESSFUL;
        if (IoForwardIrpSynchronously(e->lower, Irp)) {
            st = Irp->IoStatus.Status;
            if (NT_SUCCESS(st) && !e->started) {
                e->started = TRUE;
                /* NEVER auto-run M1 on PnP start. Only log and flush. */
                klog_reset(&g_Log);
                klog_str(&g_Log, "TB710ADSP v1.0.0.15 staged driver started (idle; IOCTL stages only)\r\n");
                klog_flush(&g_Log, g_LogPath);
            }
        }
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (minor == IRP_MN_REMOVE_DEVICE) {
        free_metas();
        UNICODE_STRING sym;
        RtlInitUnicodeString(&sym, g_SymLink);
        IoDeleteSymbolicLink(&sym);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(e->lower, Irp);
        IoDetachDevice(e->lower);
        IoDeleteDevice(Dev);
        return st;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS AdspAddDevice(PDRIVER_OBJECT Drv, PDEVICE_OBJECT Pdo) {
    UNICODE_STRING dev_name, sym_name;
    RtlInitUnicodeString(&dev_name, g_DevName);
    RtlInitUnicodeString(&sym_name, g_SymLink);
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(Drv, sizeof(ADSP_EXT), &dev_name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    ADSP_EXT *e = (ADSP_EXT *)fdo->DeviceExtension;
    e->fdo = fdo;
    e->pdo = Pdo;
    e->lower = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!e->lower) { IoDeleteDevice(fdo); return STATUS_NO_SUCH_DEVICE; }
    (void)IoCreateSymbolicLink(&sym_name, &dev_name);
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID AdspUnload(PDRIVER_OBJECT Drv) { (void)Drv; free_metas(); }

NTSTATUS DriverEntry(PDRIVER_OBJECT Drv, PUNICODE_STRING RegPath) {
    (void)RegPath;
    Drv->DriverUnload = AdspUnload;
    Drv->DriverExtension->AddDevice = AdspAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) Drv->MajorFunction[i] = AdspPassThrough;
    Drv->MajorFunction[IRP_MJ_CREATE] = AdspCreateClose;
    Drv->MajorFunction[IRP_MJ_CLOSE] = AdspCreateClose;
    Drv->MajorFunction[IRP_MJ_PNP] = AdspPnp;
    Drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AdspDeviceControl;
    return STATUS_SUCCESS;
}
