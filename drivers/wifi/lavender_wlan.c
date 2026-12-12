/*
 * lavender: Wi-Fi (WCN3990) platform probe, F0b/F2. Boot-arg gated.
 *
 *   sweetwlan=1       run the F0b platform probe (read only)
 *   sweetwlan=2       run the F2 SMEM/GLINK probe after the modem auths
 *   sweetwlan=3       also create the SMP2P out item, answer IPA and wait
 *                     for the modem READY
 *   sweetwlandelay=S  seconds to wait after boot before the F0b probe
 *                     (default 25), so the console ring flusher and the USB
 *                     live log are up
 *
 * The WCN3990 is an icnss child of the ANOC2 SMMU (SIDs 0x1a00/0x1a01), not
 * of the apps SMMU: in the DTB the icnss iommus phandle resolves to
 * /soc/arm,smmu-anoc2@16c0000. The modem DSP runs wlanmdsp.mbn and talks to
 * the chip over the CE/HTC transport. Before writing any of that, this probe
 * answers the questions that decide the port:
 *
 *   - did the bootloader leave the MSS GCC branches on (0x8a000 cfg_ahb,
 *     0x8a004 mnoc_bimc_axi, 0x8a03c snoc_axi, 0x8a040 q6_bimc_axi)?
 *   - what does the ANOC2 SMMU have for stream IDs 0x1a00/0x1a01, and is it
 *     translating, in bypass or faulting?
 *   - is the SMEM header at 0x86000000 intact?
 *   - is the WLAN MSA carve-out at 0x85700000 still zero, or did the
 *     bootloader leave something there?
 *
 * F2 (`sweetwlan=2`) is called from the modem thread after AUTH_COMPLETE and
 * reads the SMEM v12 $TOC/$PRT, the APPS/MODEM partition items, SMP2P
 * 428/435, the GLINK descriptor 478/FIFOs 479-480 and the APCS IPC register.
 * It also READS ONLY: it does not allocate SMEM items, take the hwlock or
 * ring a doorbell. Those come after this probe says what the modem created.
 *
 * The QDSP6 (0x04080000) and RMB (0x04180000) blocks are not touched by the
 * F0b probe: the modem is still in reset, and a read there can hang the bus
 * or reset the SoC. Every step is announced before the access and spaced 2 s
 * so the log leaves the machine even if the access kills it.
 *
 * Register meanings: Linux gcc-sdm660.c, arm-smmu.c and glink_smem_native
 * xprt.c, read as a behaviour reference (values only, no code copied); DTB
 * values from
 * work/briefs/wifi-wcn3990-brief.md section 1.
 */
#if defined(ARM64_BOARD_CONFIG_LAVENDER)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <vm/pmap.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <kern/locks.h>
#include <arm/caches_internal.h>
#include <vm/vm_kern.h>
#include <sys/lavender_net.h>
#include <sys/lavender_sta.h>

extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void delay(int usec);
extern void read_random(void *buffer, unsigned int numBytes);

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
extern void *lavender_alloc_wcomb_pool(uint32_t size, uint64_t *pa_out);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern int lavender_modem_fw_size(const char *name, uint32_t *size);
extern int lavender_modem_fw_read(const char *name, uint32_t off, void *dst,
    uint32_t len);
extern int lavender_modem_part_prepare(const char *name, uint32_t *size);
extern int lavender_modem_part_read(const char *name, uint32_t off, void *dst,
    uint32_t len);
extern int lavender_modem_part_write(const char *name, uint32_t off,
    const void *src, uint32_t len);
extern int lavender_modem_rmtfs_buf(uint64_t *pa, uint32_t *size);
extern int lavender_modem_rmtfs_copy(uint32_t off, void *buf, uint32_t len,
    boolean_t to_buf);
extern int lavender_modem_assign(uint32_t pa, uint32_t size,
    const uint32_t *src, int nsrc, const uint32_t *dst, const uint32_t *perm,
    int ndst);

#define GCC_PA          0x00100000u
#define GCC_SIZE        0x94000u
#define ANOC2_PA        0x016c0000u
#define ANOC2_SIZE      0x40000u
#define SMEM_PA         0x86000000u
#define SMEM_SIZE       0x00001000u
#define MSA_PA          0x85700000u
#define MSA_SIZE        0x00001000u

/* F2: the whole SMEM v12 window, the APCS IPC register and the item IDs */
#define SMEM_F2_SIZE     0x00200000u
#define SMEM_TOC_OFF     (SMEM_F2_SIZE - 0x1000u)
#define APCS_PA          0x17911000u
#define APCS_SIZE        0x00001000u
#define APCS_IPC_OFF     0x8u
#define SMEM_HOST_APPS   0x0000u
#define SMEM_HOST_MODEM  0x0001u
#define ITEM_SMP2P_OUT   428u
#define ITEM_SMP2P_IN    435u
#define ITEM_GLINK_DESC  478u
#define ITEM_GLINK_TX    479u
#define ITEM_GLINK_RX    480u
#define SMP2P_MAGIC      0x504d5324u     /* "$SMP" */
#define SMP2P_MAX_ENTRY  16
#define SMP2P_IRQ_BIT    14              /* qcom,irq-bitmask 0x4000 */
#define SMP2P_SSR_ACK    1

/* SMEM allocation lock: qcom,ipc-spinlock-sfpb @0x01f40000, lock 3 */
#define TCSR_PA          0x01f43000u
#define TCSR_SIZE        0x00001000u
#define SMEM_HWLOCK_OWNER 1u             /* APPS */

/* SMEM v12 (qcom_smem): TOC at the end of the window, partitions in it. */
struct smem_pt_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, rsvd[7];
} __attribute__((packed));
struct smem_pt {
	uint8_t magic[4];
	uint32_t version, num_entries, rsvd[5];
} __attribute__((packed));
struct smem_part_hdr {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, rsvd[3];
} __attribute__((packed));
struct smem_priv_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t pad_data, pad_hdr;
	uint32_t rsvd;
} __attribute__((packed));
struct smp2p_hdr {
	uint32_t magic;
	uint8_t version, features[3];
	uint16_t local_pid, remote_pid, total, valid;
	uint32_t flags;
} __attribute__((packed));
struct smp2p_entry {
	char name[16];
	uint32_t value;
} __attribute__((packed));

/* GCC byte offsets from GCC_PA (gcc-sdm660.c) */
#define GCC_MSS_CFG_AHB         0x8a000u
#define GCC_MSS_MNOC_BIMC_AXI   0x8a004u
#define GCC_MSS_SNOC_AXI        0x8a03cu
#define GCC_MSS_Q6_BIMC_AXI     0x8a040u
#define CBCR_EN                 (1u << 0)
#define CBCR_OFF                (1u << 31)

/* ANOC2 SMMU GR0 (arm-smmu.c, qcom,smmu-v2) */
#define SMMU_SCR0               0x0000u
#define SMMU_SACR               0x0010u
#define SMMU_IDR0               0x0020u
#define SMMU_IDR1               0x0024u
#define SMMU_IDR7               0x003cu
#define SMMU_SGFAR              0x0040u
#define SMMU_SGFSR              0x0048u
#define SMMU_SMR(n)             (0x0800u + ((n) << 2))
#define SMMU_S2CR(n)            (0x0c00u + ((n) << 2))
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_SMR_MASK_SHIFT     16
#define SMMU_SMR_MASK           0x7fffu
#define SMMU_SMR_ID             0x7fffu
#define SMMU_S2CR_TYPE_SHIFT    16
#define SMMU_S2CR_CBNDX         0xffu
#define SMMU_MAX_SMRS           128
#define WLAN_SID0               0x1a00u
#define WLAN_SID1               0x1a01u
#define WLAN_SID                0x1a00u
#define WLAN_SID_MASK           0x1u

static vm_offset_t gcc, smmu, smem, msa, apcs, tcsr;
static int wlan_chan;
static uint32_t wlan_mode;
static uint32_t g_cacheline = 0x20;

void lavender_wlan_after_modem(void);

static inline uint32_t
wlan_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static void
wlan_wait(unsigned ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&wlan_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Announce, then give the log 2 s to leave the machine. */
static void
wlan_announce(const char *what)
{
	printf("SWEET WLAN: about to %s\n", what);
	wlan_wait(2000);
}

static void
wlan_gcc(void)
{
	static const struct {
		const char *name;
		uint32_t off;
	} branches[] = {
		{ "mss_cfg_ahb",      GCC_MSS_CFG_AHB },
		{ "mss_mnoc_bimc_axi", GCC_MSS_MNOC_BIMC_AXI },
		{ "mss_snoc_axi",     GCC_MSS_SNOC_AXI },
		{ "mss_q6_bimc_axi",  GCC_MSS_Q6_BIMC_AXI },
	};
	unsigned on = 0;

	wlan_announce("read the GCC MSS branches (read only)");
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		uint32_t v = wlan_rd(gcc, branches[i].off);

		if (!(v & CBCR_OFF)) {
			on++;
		}
		printf("SWEET WLAN: gcc %s %08x (en %u, %s)\n", branches[i].name,
		    v, v & CBCR_EN, (v & CBCR_OFF) ? "OFF" : "on");
	}
	printf("SWEET WLAN: %u of 4 MSS branches are on\n", on);
}

static const char *
wlan_smmu_type(uint32_t s2cr)
{
	switch ((s2cr >> SMMU_S2CR_TYPE_SHIFT) & 3u) {
	case 0:
		return "translate";
	case 1:
		return "bypass";
	case 2:
		return "fault";
	default:
		return "reserved";
	}
}

static void
wlan_smmu(void)
{
	uint32_t idr0, idr1, n, valid = 0, wlan = 0;

	wlan_announce("read the ANOC2 SMMU global registers");
	idr0 = wlan_rd(smmu, SMMU_IDR0);
	idr1 = wlan_rd(smmu, SMMU_IDR1);
	printf("SWEET WLAN: ANOC2 sCR0 %08x sACR %08x IDR0 %08x IDR1 %08x "
	    "IDR7 %08x\n", wlan_rd(smmu, SMMU_SCR0), wlan_rd(smmu, SMMU_SACR),
	    idr0, idr1, wlan_rd(smmu, SMMU_IDR7));
	printf("SWEET WLAN: ANOC2 sGFAR %08x sGFSR %08x\n",
	    wlan_rd(smmu, SMMU_SGFAR), wlan_rd(smmu, SMMU_SGFSR));

	/*
	 * IDR0[7:0] is NUMSMRG. The architecture maximum is 128; a zero or a
	 * bogus count falls back to the full table so a WLAN SMR cannot hide.
	 */
	n = idr0 & 0xffu;
	if (n == 0 || n > SMMU_MAX_SMRS) {
		n = SMMU_MAX_SMRS;
	}
	wlan_announce("scan the SMMU stream-mapping table (SMR/S2CR)");
	for (uint32_t i = 0; i < n; i++) {
		uint32_t smr = wlan_rd(smmu, SMMU_SMR(i));
		uint32_t s2cr, id, mask;

		if (!(smr & SMMU_SMR_VALID)) {
			continue;
		}
		valid++;
		id = smr & SMMU_SMR_ID;
		mask = (smr >> SMMU_SMR_MASK_SHIFT) & SMMU_SMR_MASK;
		s2cr = wlan_rd(smmu, SMMU_S2CR(i));
		printf("SWEET WLAN: SMR[%u] %08x sid %04x mask %04x -> "
		    "S2CR %08x %s cb %u\n", i, smr, id, mask, s2cr,
		    wlan_smmu_type(s2cr), s2cr & SMMU_S2CR_CBNDX);
		if (((WLAN_SID0 & ~mask) == (id & ~mask)) ||
		    ((WLAN_SID1 & ~mask) == (id & ~mask))) {
			wlan++;
			printf("SWEET WLAN: SMR[%u] covers WLAN sid %04x\n", i,
			    id);
		}
	}
	printf("SWEET WLAN: SMMU %u SMRs scanned, %u valid, %u cover the "
	    "WLAN SIDs\n", n, valid, wlan);
}

/* Count nonzero words over the whole mapping, then dump the first 0x200. */
static void
wlan_region(const char *name, vm_offset_t base, uint32_t size)
{
	uint32_t off, nonzero = 0;

	for (off = 0; off < size; off += 4) {
		if (wlan_rd(base, off) != 0) {
			nonzero++;
		}
	}
	printf("SWEET WLAN: %s: %u of %u words are nonzero\n", name, nonzero,
	    size / 4);
	for (off = 0; off < 0x200 && off < size; off += 32) {
		printf("SWEET WLAN: %s %03x: %08x %08x %08x %08x %08x %08x "
		    "%08x %08x\n", name, off, wlan_rd(base, off),
		    wlan_rd(base, off + 4), wlan_rd(base, off + 8),
		    wlan_rd(base, off + 12), wlan_rd(base, off + 16),
		    wlan_rd(base, off + 20), wlan_rd(base, off + 24),
		    wlan_rd(base, off + 28));
	}
}

/* --- F2: SMEM / GLINK / SMP2P read-only probe ----------------------------- */

static void
wlan_magic4(const uint8_t *m, char out[5])
{
	for (int i = 0; i < 4; i++) {
		out[i] = (m[i] >= 0x20 && m[i] < 0x7f) ? (char)m[i] : '.';
	}
	out[4] = 0;
}

static struct smem_part_hdr *
wlan_f2_partition(uint8_t *base, uint16_t a, uint16_t b)
{
	struct smem_pt *pt = (struct smem_pt *)(base + SMEM_TOC_OFF);
	struct smem_pt_entry *e = (struct smem_pt_entry *)(pt + 1);
	uint32_t i, n;

	if (memcmp(pt->magic, "$TOC", 4) != 0) {
		return NULL;
	}
	n = pt->num_entries;
	if (n > 64) {
		n = 64;
	}
	for (i = 0; i < n; i++) {
		if (e[i].offset == 0 || e[i].size == 0 ||
		    e[i].offset >= SMEM_F2_SIZE) {
			continue;
		}
		if ((e[i].host0 == a && e[i].host1 == b) ||
		    (e[i].host0 == b && e[i].host1 == a)) {
			g_cacheline = e[i].cacheline != 0 ? e[i].cacheline :
			    0x20;
			return (struct smem_part_hdr *)(base + e[i].offset);
		}
	}
	return NULL;
}

static void
wlan_f2_toc(uint8_t *base)
{
	struct smem_pt *pt = (struct smem_pt *)(base + SMEM_TOC_OFF);
	struct smem_pt_entry *e = (struct smem_pt_entry *)(pt + 1);
	char magic[5];
	uint32_t i, n;

	if (memcmp(pt->magic, "$TOC", 4) != 0) {
		wlan_magic4((const uint8_t *)pt->magic, magic);
		printf("SWEET WLAN: no $TOC at %08x (got %s)\n",
		    SMEM_PA + SMEM_TOC_OFF, magic);
		return;
	}
	n = pt->num_entries;
	printf("SWEET WLAN: $TOC ver %u entries %u\n", pt->version, n);
	if (n > 64) {
		n = 64;
	}
	for (i = 0; i < n; i++) {
		struct smem_part_hdr *p;
		char pm[5];

		if (e[i].offset == 0 || e[i].size == 0) {
			continue;
		}
		printf("SWEET WLAN: toc[%u] off %05x size %05x host %04x/%04x "
		    "flags %x cl %x\n", i, e[i].offset, e[i].size, e[i].host0,
		    e[i].host1, e[i].flags, e[i].cacheline);
		/*
		 * 0713: only read partitions with an APPS host. The 0712 boot
		 * hung on the first modem<->adsp partition (0x1/0x2) header;
		 * cross-subsystem SMEM is not readable from the AP.
		 */
		if (e[i].host0 != SMEM_HOST_APPS &&
		    e[i].host1 != SMEM_HOST_APPS) {
			printf("SWEET WLAN:   (no APPS host, not read)\n");
			continue;
		}
		if (e[i].offset >= SMEM_F2_SIZE - sizeof(*p)) {
			continue;
		}
		p = (struct smem_part_hdr *)(base + e[i].offset);
		wlan_magic4((const uint8_t *)p->magic, pm);
		printf("SWEET WLAN:   part %s host %04x/%04x size %x free %x/%x\n",
		    pm, p->host0, p->host1, p->size, p->free_uncached,
		    p->free_cached);
	}
}

static void *
wlan_f2_item(struct smem_part_hdr *p, uint16_t item, uint32_t *size)
{
	uint8_t *e, *end;

	if (p == NULL || memcmp(p->magic, "$PRT", 4) != 0 ||
	    p->free_uncached > p->size) {
		return NULL;
	}
	e = (uint8_t *)p + sizeof(*p);
	end = (uint8_t *)p + p->free_uncached;
	while (e + sizeof(struct smem_priv_entry) <= end) {
		struct smem_priv_entry *h = (struct smem_priv_entry *)e;

		if (h->canary != 0xa5a5) {
			return NULL;
		}
		if (h->item == item) {
			if (size != NULL) {
				*size = h->size - h->pad_data;
			}
			return e + sizeof(*h) + h->pad_hdr;
		}
		e += sizeof(*h) + h->pad_hdr + h->size;
	}
	return NULL;
}

static void
wlan_f2_items(struct smem_part_hdr *p)
{
	uint8_t *e, *end;
	unsigned n = 0;

	if (memcmp(p->magic, "$PRT", 4) != 0 || p->free_uncached > p->size) {
		char pm[5];

		wlan_magic4((const uint8_t *)p->magic, pm);
		printf("SWEET WLAN: partition is not $PRT (%s, free %x/%x)\n",
		    pm, p->free_uncached, p->size);
		return;
	}
	e = (uint8_t *)p + sizeof(*p);
	end = (uint8_t *)p + p->free_uncached;
	while (e + sizeof(struct smem_priv_entry) <= end && n < 96) {
		struct smem_priv_entry *h = (struct smem_priv_entry *)e;

		if (h->canary != 0xa5a5) {
			printf("SWEET WLAN: item walk stops at %u (canary %04x)\n",
			    n, h->canary);
			return;
		}
		printf("SWEET WLAN: item %u size %u pad %u/%u\n", h->item,
		    h->size, h->pad_data, h->pad_hdr);
		if (h->item == ITEM_GLINK_DESC && h->size >= 32) {
			uint32_t *d = (uint32_t *)(void *)(e + sizeof(*h) +
			    h->pad_hdr);

			printf("SWEET WLAN: glink desc %08x %08x %08x %08x "
			    "%08x %08x %08x %08x\n", d[0], d[1], d[2], d[3],
			    d[4], d[5], d[6], d[7]);
		}
		e += sizeof(*h) + h->pad_hdr + h->size;
		n++;
	}
	printf("SWEET WLAN: %u items, free_uncached %x free_cached %x\n", n,
	    p->free_uncached, p->free_cached);
}

/*
 * 0716: cached SMEM entries grow DOWN from the end and the header comes
 * AFTER the data: downstream qcom_smem has cached_entry_to_item(e) = e - size
 * and cached_entry_next(e) = e - size - ALIGN(sizeof(e), cacheline). The
 * modem's GLINK TX FIFO (item 480, 0x4000 bytes) is one of these, so the
 * uncached walk never saw it. With size 0x94000 and free_cached 0x8ffe0 the
 * header sits at 0x93fe0 and the data at 0x8ffe0.
 */
static uint32_t
wlan_cached_hdr(void)
{
	uint32_t cl = g_cacheline != 0 ? g_cacheline : 0x20;

	return (sizeof(struct smem_priv_entry) + cl - 1) & ~(cl - 1);
}

static void *
wlan_f2_item_cached(struct smem_part_hdr *p, uint16_t item, uint32_t *size)
{
	uint8_t *base = (uint8_t *)p;
	uint32_t hdr = wlan_cached_hdr();
	uint32_t pos, last;

	if (p == NULL || memcmp(p->magic, "$PRT", 4) != 0 ||
	    p->free_cached > p->size || p->size < hdr) {
		return NULL;
	}
	last = p->free_cached;
	pos = p->size - hdr;
	while (pos >= last && pos + sizeof(struct smem_priv_entry) <= p->size) {
		struct smem_priv_entry *e =
		    (struct smem_priv_entry *)(base + pos);

		if (e->canary != 0xa5a5) {
			return NULL;
		}
		if (e->item == item) {
			if (e->size > pos) {
				return NULL;
			}
			if (size != NULL) {
				*size = e->size - e->pad_data;
			}
			return base + pos - e->size;
		}
		if (e->size + hdr > pos - last) {
			return NULL;
		}
		pos -= e->size + hdr;
	}
	return NULL;
}

static void
wlan_f2_items_cached(struct smem_part_hdr *p)
{
	uint8_t *base = (uint8_t *)p;
	uint32_t hdr = wlan_cached_hdr();
	uint32_t pos, last;
	unsigned n = 0;

	if (p->free_cached > p->size || p->size < hdr) {
		printf("SWEET WLAN: cached area %x/%x (not walked)\n",
		    p->free_cached, p->size);
		return;
	}
	last = p->free_cached;
	pos = p->size - hdr;
	while (pos >= last && pos + sizeof(struct smem_priv_entry) <= p->size &&
	    n < 64) {
		struct smem_priv_entry *h =
		    (struct smem_priv_entry *)(base + pos);

		if (h->canary != 0xa5a5) {
			printf("SWEET WLAN: cached walk stops at %u (canary "
			    "%04x)\n", n, h->canary);
			break;
		}
		printf("SWEET WLAN: cached item %u size %u pad %u/%u at %x\n",
		    h->item, h->size, h->pad_data, h->pad_hdr, pos);
		if (h->size + hdr > pos - last) {
			break;
		}
		pos -= h->size + hdr;
		n++;
	}
	printf("SWEET WLAN: %u cached items, free_cached %x size %x cl %x\n",
	    n, p->free_cached, p->size, g_cacheline);
}

/* --- F2 step 2: SMP2P out (writes SMEM under the APPS hwlock) ------------ */

static boolean_t
wlan_smem_lock(void)
{
	volatile uint32_t *reg = (volatile uint32_t *)tcsr;

	if (tcsr == 0) {
		return FALSE;
	}
	for (int i = 0; i < 1000; i++) {
		*reg = SMEM_HWLOCK_OWNER;
		__asm__ volatile("dsb sy" ::: "memory");
		if (*reg == SMEM_HWLOCK_OWNER) {
			return TRUE;
		}
		wlan_wait(1);
	}
	printf("SWEET WLAN: SMEM hwlock busy (owner %u)\n", *reg);
	return FALSE;
}

static void
wlan_smem_unlock(void)
{
	if (tcsr != 0) {
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)tcsr = 0;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static void *
wlan_smem_alloc(struct smem_part_hdr *p, uint16_t item, uint32_t size)
{
	uint32_t aligned = (size + 7) & ~7u;
	uint32_t need = sizeof(struct smem_priv_entry) + aligned;
	void *v;

	v = wlan_f2_item(p, item, NULL);
	if (v != NULL) {
		return v;
	}
	if (tcsr == 0 || !wlan_smem_lock()) {
		return NULL;
	}
	v = wlan_f2_item(p, item, NULL);
	if (v == NULL && p->free_uncached + need <= p->free_cached &&
	    p->free_uncached + need <= p->size) {
		struct smem_priv_entry *h = (struct smem_priv_entry *)
		    ((uint8_t *)p + p->free_uncached);
		uint8_t *d = (uint8_t *)(h + 1);

		h->canary = 0xa5a5;
		h->item = item;
		h->size = aligned;
		h->pad_data = (uint16_t)(aligned - size);
		h->pad_hdr = 0;
		h->rsvd = 0;
		for (uint32_t i = 0; i < aligned; i++) {
			d[i] = 0;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		p->free_uncached += need;
		__asm__ volatile("dsb sy" ::: "memory");
		v = d;
	} else if (v == NULL) {
		printf("SWEET WLAN: SMEM partition full (%x..%x need %x)\n",
		    p->free_uncached, p->free_cached, need);
	}
	wlan_smem_unlock();
	return v;
}

static void
wlan_smp2p_kick(void)
{
	if (apcs != 0) {
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)(apcs + APCS_IPC_OFF) =
		    1u << SMP2P_IRQ_BIT;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static boolean_t
wlan_name_eq(const char *a, const char *b)
{
	for (int i = 0; i < 16; i++) {
		if (a[i] != b[i]) {
			return FALSE;
		}
		if (a[i] == 0) {
			return TRUE;
		}
	}
	return TRUE;
}

static volatile uint32_t *
wlan_smp2p_find(struct smp2p_hdr *h, const char *name)
{
	struct smp2p_entry *e = (struct smp2p_entry *)(h + 1);
	uint32_t i;

	if (h->magic != SMP2P_MAGIC) {
		return NULL;
	}
	for (i = 0; i < h->valid && i < SMP2P_MAX_ENTRY; i++) {
		if (wlan_name_eq(e[i].name, name)) {
			return &e[i].value;
		}
	}
	return NULL;
}

static volatile uint32_t *
wlan_smp2p_add(struct smp2p_hdr *h, const char *name, uint32_t value)
{
	struct smp2p_entry *e = (struct smp2p_entry *)(h + 1);
	volatile uint32_t *v = wlan_smp2p_find(h, name);
	uint32_t i;

	if (v != NULL) {
		return v;
	}
	if (h->valid >= h->total || h->valid >= SMP2P_MAX_ENTRY) {
		return NULL;
	}
	for (i = 0; i < 16; i++) {
		e[h->valid].name[i] = 0;
	}
	for (i = 0; i < 15 && name[i] != 0; i++) {
		e[h->valid].name[i] = name[i];
	}
	e[h->valid].value = value;
	__asm__ volatile("dsb sy" ::: "memory");
	h->valid++;
	wlan_smp2p_kick();
	return &e[h->valid - 1].value;
}

static void
wlan_f2_smp2p(struct smem_part_hdr *p, uint16_t item, const char *label)
{
	uint32_t size = 0, total, avail, i;
	struct smp2p_hdr *h;
	struct smp2p_entry *ent;

	h = (struct smp2p_hdr *)wlan_f2_item(p, item, &size);
	if (h == NULL) {
		printf("SWEET WLAN: smp2p %s item %u absent\n", label, item);
		return;
	}
	if (size < sizeof(*h)) {
		printf("SWEET WLAN: smp2p %s item %u too small (%u)\n", label,
		    item, size);
		return;
	}
	printf("SWEET WLAN: smp2p %s item %u size %u magic %08x ver %u "
	    "pid %u/%u total %u valid %u flags %x\n", label, item, size,
	    h->magic, h->version, h->local_pid, h->remote_pid, h->total,
	    h->valid, h->flags);
	if (h->magic != SMP2P_MAGIC) {
		return;
	}
	total = h->total;
	avail = (size - sizeof(*h)) / sizeof(*ent);
	if (total > avail) {
		total = avail;
	}
	if (total > 16) {
		total = 16;
	}
	ent = (struct smp2p_entry *)(h + 1);
	for (i = 0; i < total; i++) {
		char name[17];

		memcpy(name, ent[i].name, 16);
		name[16] = 0;
		printf("SWEET WLAN: smp2p %s[%u] %s = %08x\n", label, i, name,
		    ent[i].value);
	}
}

/* --- F2 step 3: GLINK over SMEM + QRTR ----------------------------------- */

#define GLINK_TX_SIZE     0x4000u
#define GLINK_IRQ_BIT     15
#define GLINK_FEATURES    1             /* INTENT_REUSE */
#define GLINK_CHAN_NAME   "IPCRTR"
#define GLINK_LCID        1
#define GLINK_OUR_INTENTS 8
#define GLINK_INTENT_SIZE 0x4400u
#define GLINK_MAX_INTENTS 128

#define CMD_VERSION           0
#define CMD_VERSION_ACK       1
#define CMD_OPEN              2
#define CMD_CLOSE             3
#define CMD_OPEN_ACK          4
#define CMD_INTENT            5
#define CMD_RX_DONE           6
#define CMD_RX_INTENT_REQ     7
#define CMD_RX_INTENT_REQ_ACK 8
#define CMD_TX_DATA           9
#define CMD_CLOSE_ACK         11
#define CMD_TX_DATA_CONT      12
#define CMD_READ_NOTIF        13
#define CMD_RX_DONE_W_REUSE   14
#define CMD_SIGNALS           15

#define QRTR_NODE_APPS    1
#define QRTR_PORT_CTRL    0xfffffffeu
#define QRTR_NODE_BCAST   0xffffffffu
#define QRTR_TYPE_DATA    1
#define QRTR_TYPE_HELLO   2
#define QRTR_TYPE_NEW_LOOKUP 3
#define QRTR_TYPE_NEW_SERVER 4
#define QRTR_TYPE_RESUME_TX 7
#define QMI_SVC_WLFW      0x45
#define QMI_REQ           0
#define QMI_RESP          2

/*
 * Host services (topaz layout): the modem's elf loader fetches
 * /readonly/firmware/image/<file> through the AP tftp server announced on
 * QRTR service 4096. Sessions live on 0x4100 + slot.
 */
#define TFTP_SVC          4096
#define PORT_TFTP         0x4002
#define PORT_SESS_BASE    0x4100
#define TFTP_MAX_SESS     16
#define TFTP_BLK          16384

#define TFTP_RRQ          1
#define TFTP_WRQ          2
#define TFTP_DATA         3
#define TFTP_ACK          4
#define TFTP_ERROR        5
#define TFTP_OACK         6

#define RMTFS_SVC         14
#define PORT_RMTFS        0x4000
#define RMTFS_SECTOR      512

struct glink_msg {
	uint16_t cmd, p1;
	uint32_t p2;
} __attribute__((packed));
struct glink_data_hdr {
	struct glink_msg m;
	uint32_t chunk, left;
} __attribute__((packed));
struct qrtr_hdr_v1 {
	uint32_t version, type, src_node, src_port, confirm_rx, size;
	uint32_t dst_node, dst_port;
} __attribute__((packed));
struct qrtr_hdr_v2 {
	uint8_t version, type, flags, optlen;
	uint32_t size;
	uint16_t src_node, src_port, dst_node, dst_port;
} __attribute__((packed));
struct qrtr_ctrl {
	uint32_t cmd, a, b, c, d;
} __attribute__((packed));

static struct smem_part_hdr *g_part;
static volatile uint32_t *g_desc;
static uint8_t *g_tx, *g_rx;
static uint32_t g_rx_len, g_features = GLINK_FEATURES, g_rcid;
static uint32_t g_next_intent = 1;
static boolean_t g_remote_open, g_open_sent, g_open_acked, g_intents_sent;
static boolean_t g_intent_req_sent;
static struct {
	uint32_t id, size;
	boolean_t used;
} g_ri[GLINK_MAX_INTENTS];
static unsigned g_ri_count;
static uint8_t g_asm[GLINK_INTENT_SIZE];
static uint32_t g_asm_len;
static uint32_t q_ver = 1, q_modem_node = QRTR_NODE_BCAST;
static boolean_t q_hello_sent, q_hello_rx, q_wlfw_seen;
static uint8_t q_tx[4 + TFTP_BLK + 80];
static uint8_t q_pending[4 + TFTP_BLK + 80];
static uint32_t q_pending_len;
static boolean_t g_qrtr_ctl;
static uint32_t q_pending_dport, q_last_dport;
#define Q_CTRL_SLOTS 4
#define Q_CTRL_SIZE  80
static uint8_t q_ctrl[Q_CTRL_SLOTS][Q_CTRL_SIZE];
static uint32_t q_ctrl_len[Q_CTRL_SLOTS];
static unsigned q_ctrl_head, q_ctrl_tail;
static unsigned g_ms, g_tx_msgs, g_rx_msgs;
static uint32_t g_last_desc[4];
static uint32_t g_last_intent_size, g_last_miss_len, g_max_intent_size;

static void
wlan_mb(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
wlan_rx_avail(void)
{
	uint32_t h, t;

	if (g_desc == NULL || g_rx == NULL) {
		return 0;
	}
	h = g_desc[3];
	t = g_desc[2];
	return h >= t ? h - t : g_rx_len - t + h;
}

static void
wlan_rx_peek(uint32_t off, void *dst, uint32_t n)
{
	uint32_t t = g_desc[2] + off;
	uint32_t n1;

	if (t >= g_rx_len) {
		t -= g_rx_len;
	}
	n1 = MIN(n, g_rx_len - t);
	memcpy(dst, g_rx + t, n1);
	if (n > n1) {
		memcpy((uint8_t *)dst + n1, g_rx, n - n1);
	}
}

static void
wlan_rx_advance(uint32_t n)
{
	uint32_t t = g_desc[2] + n;

	if (t >= g_rx_len) {
		t -= g_rx_len;
	}
	wlan_mb();
	g_desc[2] = t;
}

static uint32_t
wlan_tx_put(uint32_t head, const void *src, uint32_t n)
{
	uint32_t n1 = MIN(n, GLINK_TX_SIZE - head);

	memcpy(g_tx + head, src, n1);
	if (n > n1) {
		memcpy(g_tx, (const uint8_t *)src + n1, n - n1);
	}
	head += n;
	return head >= GLINK_TX_SIZE ? head - GLINK_TX_SIZE : head;
}

static boolean_t
wlan_tx_write(const void *hdr, uint32_t hlen, const void *data, uint32_t dlen)
{
	uint32_t head = 0, tail = 0, avail = 0, need;
	static uint32_t last_full;

	if (g_desc == NULL || g_tx == NULL) {
		return FALSE;
	}
	need = (hlen + dlen + 7) & ~7u;
	/*
	 * Never wait for the modem here: this runs inside the RX handler,
	 * so blocking stops the very processing that frees the FIFO and
	 * deadlocks the transfer (0747 stalled at block 800). The caller
	 * queues the packet and the poll loop retries.
	 */
	head = g_desc[1];
	tail = g_desc[0];
	avail = tail <= head ? GLINK_TX_SIZE - head + tail : tail - head;
	avail = avail < 8 ? 0 : avail - 8;
	if (avail < need) {
		if (last_full != need) {
			last_full = need;
			printf("SWEET WLAN: glink TX busy (%u need, %u free)\n",
			    need, avail);
		}
		return FALSE;
	}
	last_full = 0;
	head = wlan_tx_put(head, hdr, hlen);
	if (dlen != 0) {
		head = wlan_tx_put(head, data, dlen);
	}
	head = (head + 7) & ~7u;
	if (head >= GLINK_TX_SIZE) {
		head -= GLINK_TX_SIZE;
	}
	wlan_mb();
	g_desc[1] = head;
	wlan_mb();
	if (apcs != 0) {
		*(volatile uint32_t *)(apcs + APCS_IPC_OFF) =
		    1u << GLINK_IRQ_BIT;
	}
	wlan_mb();
	g_tx_msgs++;
	return TRUE;
}

static void
wlan_glink_cmd(uint16_t cmd, uint16_t p1, uint32_t p2)
{
	struct glink_msg m = { cmd, p1, p2 };

	(void)wlan_tx_write(&m, sizeof(m), NULL, 0);
}

#define GLINK_LCID_DIAG_CNTL  2u
#define GLINK_LCID_DIAG       3u
#define GLINK_LCID_DIAG_CMD   4u
static uint32_t g_diag_cntl_rcid, g_diag_rcid, g_diag_cmd_rcid;
static uint32_t g_diag_cntl_ri_id;
static boolean_t g_diag_cntl_ri_valid;

static void
wlan_diag_send_feature(void)
{
	struct {
		struct glink_msg m;
		uint32_t chunk, left;
		uint32_t cmd_type, data_len, mask_len;
		uint8_t  mask[4];
	} __attribute__((packed)) pkt;

	if (!g_diag_cntl_ri_valid) {
		return;
	}
	memset(&pkt, 0, sizeof(pkt));
	pkt.m.cmd = CMD_TX_DATA;
	pkt.m.p1 = GLINK_LCID_DIAG_CNTL;
	pkt.m.p2 = g_diag_cntl_ri_id;
	pkt.chunk = 14u;
	pkt.left = 0u;
	pkt.cmd_type = 11u; /* DIAG_CTRL_MSG_FEATURE */
	pkt.data_len = 6u;
	pkt.mask_len = 2u;
	g_diag_cntl_ri_valid = FALSE;
	(void)wlan_tx_write(&pkt, 16u + 16u, NULL, 0);
	printf("SWEET WLAN: DIAG_CNTL replied DIAG_CTRL_MSG_FEATURE\n");
}

static void
wlan_glink_open_ch(uint16_t lcid, const char *ch_name, uint16_t name_len)
{
	struct {
		struct glink_msg m;
		char name[16];
	} __attribute__((packed)) req;
	uint32_t total = (uint32_t)((8u + name_len + 7u) & ~7u);

	memset(&req, 0, sizeof(req));
	req.m.cmd = CMD_OPEN;
	req.m.p1 = lcid;
	req.m.p2 = name_len;
	if (name_len <= sizeof(req.name)) {
		memcpy(req.name, ch_name, name_len);
	}
	(void)wlan_tx_write(&req, total, NULL, 0);
}

static void
wlan_glink_intents_ch(uint16_t lcid, uint32_t count, uint32_t size)
{
	struct {
		struct glink_msg m;
		uint32_t pair[2 * GLINK_OUR_INTENTS];
	} __attribute__((packed)) m = { { CMD_INTENT, lcid, count } };

	for (uint32_t i = 0; i < count && i < GLINK_OUR_INTENTS; i++) {
		m.pair[2 * i] = size;
		m.pair[2 * i + 1] = g_next_intent++;
	}
	(void)wlan_tx_write(&m, sizeof(struct glink_msg) + 8 * count, NULL, 0);
}

static void
wlan_glink_open(void)
{
	struct {
		struct glink_msg m;
		char name[8];
	} __attribute__((packed)) req = { { CMD_OPEN, GLINK_LCID,
		sizeof(GLINK_CHAN_NAME) }, GLINK_CHAN_NAME };

	(void)wlan_tx_write(&req, sizeof(req), NULL, 0);
	g_open_sent = TRUE;
	/*
	 * 0754: Proactively open DIAG_CNTL and DIAG channels on APPS<->MODEM
	 * GLINK and post RX intents so MPSS's diag task does not block and
	 * trigger dog_hb.c:266 "Task starvation: diag, ping: 4" SSR FATAL
	 * ~15 s after modem boot.
	 */
	wlan_glink_open_ch(GLINK_LCID_DIAG_CNTL, "DIAG_CNTL", 10);
	wlan_glink_open_ch(GLINK_LCID_DIAG, "DIAG", 5);
	wlan_glink_open_ch(GLINK_LCID_DIAG_CMD, "DIAG_CMD", 9);
}

static void
wlan_glink_intents(uint32_t count, uint32_t size)
{
	struct {
		struct glink_msg m;
		uint32_t pair[2 * GLINK_OUR_INTENTS];
	} __attribute__((packed)) m = { { CMD_INTENT, GLINK_LCID, count } };

	for (uint32_t i = 0; i < count && i < GLINK_OUR_INTENTS; i++) {
		m.pair[2 * i] = size;
		m.pair[2 * i + 1] = g_next_intent++;
	}
	(void)wlan_tx_write(&m, sizeof(struct glink_msg) + 8 * count, NULL, 0);
}

static boolean_t
wlan_chan_up(void)
{
	return g_remote_open && g_open_acked;
}

static const char *
wlan_svc_name(uint32_t svc)
{
	switch (svc) {
	case 0x45: return "WLFW";
	case 0x0e: return "rmtfs";
	case 0x40: return "servreg-loc";
	case 0x42: return "servreg-notif";
	case 0x2b: return "ssctl";
	case 0x31: return "ipa";
	case 0x01: return "wds";
	case 0x02: return "dms";
	case 0x03: return "nas";
	case 0x0b: return "uim";
	case 0x1a: return "wda";
	default:   return "";
	}
}

/* Queue one QRTR packet into a modem RX intent; one pending packet at a time. */
static boolean_t
wlan_glink_send_now(const void *data, uint32_t len)
{
	unsigned i;

	for (i = 0; i < g_ri_count; i++) {
		if (!g_ri[i].used && g_ri[i].size >= len) {
			break;
		}
	}
	if (i == g_ri_count) {
		return FALSE;
	}
	{
		struct glink_data_hdr h = { { CMD_TX_DATA, GLINK_LCID,
		    g_ri[i].id }, len, 0 };

		g_ri[i].used = TRUE;
		if (!wlan_tx_write(&h, sizeof(h), data, len)) {
			g_ri[i].used = FALSE;
			return FALSE;
		}
	}
	return TRUE;
}

static boolean_t
wlan_glink_send(const void *data, uint32_t len)
{
	unsigned i;
	uint32_t maxs = 0, all = 0;

	if (q_pending_len != 0) {
		return FALSE;
	}
	if (wlan_glink_send_now(data, len)) {
		return TRUE;
	}
	for (i = 0; i < g_ri_count; i++) {
		if (g_ri[i].size > all) {
			all = g_ri[i].size;
		}
		if (g_ri[i].size > maxs && !g_ri[i].used) {
			maxs = g_ri[i].size;
		}
	}
	if (len != g_last_miss_len) {
		g_last_miss_len = len;
		printf("SWEET WLAN: glink no intent for %u (free max "
		    "%x, all max %x, n %u, q %u)\n", len, maxs, all,
		    g_ri_count, q_pending_len);
	}
	if (len <= sizeof(q_pending)) {
		memcpy(q_pending, data, len);
		q_pending_len = len;
		q_pending_dport = q_last_dport;
	}
	if (!g_intent_req_sent) {
		wlan_glink_cmd(CMD_RX_INTENT_REQ, GLINK_LCID, len);
		g_intent_req_sent = TRUE;
	}
	return FALSE;
}

/*
 * Control traffic (QRTR RESUME_TX credits) must never be dropped: if it
 * is, the peer's flow-control window fills, its TFTP thread blocks in
 * qrtr_sendmsg and the transfer stalls silently (0750 died at ~block
 * 780). Small packets, separate ring, flushed every poll.
 */
static boolean_t
wlan_glink_send_ctl(const void *data, uint32_t len)
{
	if (wlan_glink_send_now(data, len)) {
		return TRUE;
	}
	if (len <= Q_CTRL_SIZE) {
		memcpy(q_ctrl[q_ctrl_head], data, len);
		q_ctrl_len[q_ctrl_head] = len;
		q_ctrl_head = (q_ctrl_head + 1) % Q_CTRL_SLOTS;
		if (q_ctrl_head == q_ctrl_tail) {
			q_ctrl_tail = (q_ctrl_tail + 1) % Q_CTRL_SLOTS;
		}
	}
	if (!g_intent_req_sent) {
		wlan_glink_cmd(CMD_RX_INTENT_REQ, GLINK_LCID, len);
		g_intent_req_sent = TRUE;
	}
	return FALSE;
}

static void
wlan_glink_ctl_flush(void)
{
	while (q_ctrl_tail != q_ctrl_head) {
		if (!wlan_glink_send_now(q_ctrl[q_ctrl_tail],
		    q_ctrl_len[q_ctrl_tail])) {
			break;
		}
		q_ctrl_tail = (q_ctrl_tail + 1) % Q_CTRL_SLOTS;
	}
}

static boolean_t
wlan_qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node,
    uint32_t dst_port, const void *payload, uint32_t len)
{
	uint32_t hlen, total;

	if (len + 40 > sizeof(q_tx)) {
		return FALSE;
	}
	memset(q_tx, 0, sizeof(q_tx));
	if (q_ver == 2) {
		struct qrtr_hdr_v2 *h = (struct qrtr_hdr_v2 *)(void *)q_tx;

		h->version = 2;
		h->type = (uint8_t)type;
		h->flags = type == QRTR_TYPE_DATA ? 1 : 0;
		h->size = len;
		h->src_node = QRTR_NODE_APPS;
		h->src_port = (uint16_t)src_port;
		h->dst_node = (uint16_t)dst_node;
		h->dst_port = (uint16_t)dst_port;
		hlen = sizeof(*h);
	} else {
		struct qrtr_hdr_v1 *h = (struct qrtr_hdr_v1 *)(void *)q_tx;

		h->version = 1;
		h->type = type;
		h->src_node = QRTR_NODE_APPS;
		h->src_port = src_port;
		h->confirm_rx = type == QRTR_TYPE_DATA ? 1 : 0;
		h->size = len;
		h->dst_node = dst_node;
		h->dst_port = dst_port;
		hlen = sizeof(*h);
	}
	memcpy(q_tx + hlen, payload, len);
	total = (hlen + len + 3) & ~3u;
	q_last_dport = dst_port;
	if (g_qrtr_ctl) {
		g_qrtr_ctl = FALSE;
		return wlan_glink_send_ctl(q_tx, total);
	}
	return wlan_glink_send(q_tx, total);
}

/* Same packet, but the control ring keeps it when no intent is free. */
static boolean_t
wlan_qrtr_send_ctl(uint32_t type, uint32_t src_port, uint32_t dst_node,
    uint32_t dst_port, const void *payload, uint32_t len)
{
	boolean_t ok;

	g_qrtr_ctl = TRUE;
	ok = wlan_qrtr_send(type, src_port, dst_node, dst_port, payload, len);
	g_qrtr_ctl = FALSE;
	return ok;
}

/* --- F2 step 5: tftp host service (firmware files) ----------------------- */

struct tftp_sess {
	boolean_t used, last, write, wr_src;
	boolean_t has_wsize, has_timeout, has_tsize, has_rsize, has_seek;
	uint32_t node, port, rport, size, blk, sent, wlen;
	uint32_t wsize, timeout, rsize, seek;
	uint32_t seq, last_ms, last_ack;
	uint8_t *ram;
	uint32_t ram_len;
	char name[13];
	char path[64];
};

static struct tftp_sess t_sess[TFTP_MAX_SESS];
static uint32_t t_seq;
static uint8_t t_pkt[4 + TFTP_BLK];
static uint8_t t_wr[64 * 1024];
static uint32_t t_wr_len;
static char t_wr_name[64];
/* 0731: Persistent firmware RAM cache — survives tftp evict / RRQ retries. */
static char t_cache_name[13];
static uint8_t *t_cache_ram;
static uint32_t t_cache_len;

static void wlan_tftp_sess_rx(uint32_t port, uint32_t src_port,
    const uint8_t *d, uint32_t len);

static void
wlan_tftp_free_ram(struct tftp_sess *s)
{
	if (s->ram != NULL) {
		if (s->ram != t_cache_ram) {
			kmem_free(kernel_map, (vm_offset_t)s->ram, (vm_size_t)round_page(s->ram_len));
		}
		s->ram = NULL;
		s->ram_len = 0;
	}
}

static void
wlan_tftp_precache(const char *name)
{
	uint32_t sz = 0;
	vm_offset_t rva = 0;
	int rd;

	if (t_cache_ram != NULL && strcmp(t_cache_name, name) == 0) {
		return;
	}
	if (lavender_modem_fw_size(name, &sz) != 0 || sz == 0 || sz > (8u << 20)) {
		return;
	}
	if (kmem_alloc(kernel_map, &rva, (vm_size_t)round_page(sz),
	    KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return;
	}
	rd = lavender_modem_fw_read(name, 0, (void *)rva, sz);
	if (rd == (int)sz) {
		if (t_cache_ram != NULL) {
			kmem_free(kernel_map, (vm_offset_t)t_cache_ram,
			    (vm_size_t)round_page(t_cache_len));
		}
		strlcpy(t_cache_name, name, sizeof(t_cache_name));
		t_cache_ram = (uint8_t *)rva;
		t_cache_len = sz;
		printf("SWEET WLAN: tftp pre-cached %s (%u bytes in RAM)\n", name, sz);
	} else {
		kmem_free(kernel_map, rva, (vm_size_t)round_page(sz));
	}
}

static boolean_t
wlan_tftp_active(void)
{
	for (unsigned i = 0; i < TFTP_MAX_SESS; i++) {
		if (t_sess[i].used && !t_sess[i].write) {
			return TRUE;
		}
	}
	return FALSE;
}

static void
wlan_tftp_reply(struct tftp_sess *s, uint32_t n)
{
	wlan_qrtr_send(QRTR_TYPE_DATA, s->port, s->node, s->rport, t_pkt, n);
}

static void
wlan_tftp_error(struct tftp_sess *s, uint16_t code, const char *msg)
{
	uint32_t n = 4;

	t_pkt[0] = 0;
	t_pkt[1] = TFTP_ERROR;
	t_pkt[2] = (uint8_t)(code >> 8);
	t_pkt[3] = (uint8_t)code;
	for (uint32_t i = 0; msg[i] != 0 && n + 1 < sizeof(t_pkt); i++) {
		t_pkt[n++] = (uint8_t)msg[i];
	}
	t_pkt[n++] = 0;
	wlan_tftp_reply(s, n);
}

static void
wlan_tftp_data(struct tftp_sess *s, uint32_t block)
{
	uint32_t off = s->seek + (block - 1) * s->blk;
	uint32_t n = 0;
	int r;

	if (s->wr_src && off < s->size) {
		n = MIN(s->blk, s->size - off);
		memcpy(t_pkt + 4, t_wr + off, n);
	} else if (s->ram != NULL && off < s->ram_len) {
		n = MIN(s->blk, s->ram_len - off);
		memcpy(t_pkt + 4, s->ram + off, n);
	} else if (!s->wr_src && off < s->size) {
		r = lavender_modem_fw_read(s->name, off, t_pkt + 4, s->blk);
		if (r < 0) {
			printf("SWEET WLAN: tftp %s read %u failed %d\n", s->name,
			    off, r);
			wlan_tftp_error(s, 2, "read error");
			wlan_tftp_free_ram(s);
			s->used = FALSE;
			return;
		}
		n = (uint32_t)r;
	}
	t_pkt[0] = 0;
	t_pkt[1] = TFTP_DATA;
	t_pkt[2] = (uint8_t)(block >> 8);
	t_pkt[3] = (uint8_t)block;
	s->sent = block;
	s->last = n < s->blk;
	if (block <= 3 || (block % 100) == 0) {
		printf("SWEET WLAN: tftp %s block %u/%u\n", s->name, block,
		    (s->size + s->blk - 1) / s->blk);
	}
	wlan_tftp_reply(s, 4 + n);
	s->last_ms = g_ms;
	if (block <= 3) {
		printf("SWEET WLAN: tftp %s block %u -> q %u tx %u\n",
		    s->name, block, q_pending_len, g_tx_msgs);
	}
}

/* Send up to wsize DATA blocks, stopping at the real end of the file. */
static void
wlan_tftp_window(struct tftp_sess *s, uint32_t from)
{
	uint32_t n = s->has_wsize ? s->wsize : 1;

	if (n < 1) {
		n = 1;
	}
	if (n > 16) {
		n = 16;
	}
	for (uint32_t k = 0; k < n; k++) {
		uint32_t block = from + k;
		uint32_t off = s->seek + (block - 1) * s->blk;

		if (off >= s->size) {
			break;          /* past the last real block */
		}
		/*
		 * There is only one pending slot: a second block sent while
		 * it is busy is dropped silently (the modem grants RX
		 * intents at its own pace). Stop and let the ACKs drive.
		 */
		if (q_pending_len != 0) {
			break;
		}
		wlan_tftp_data(s, block);
		if (s->last) {
			break;
		}
	}
}

/* /readonly/firmware/image/wlanmdsp.mbn -> WLANMDSP.MBN (8.3, uppercase). */
static boolean_t
wlan_tftp_fname(const char *path, char *out, size_t max)
{
	const char *base = path;
	size_t k = 0;

	for (const char *p = path; *p != 0; p++) {
		if (*p == '/') {
			base = p + 1;
		}
	}
	if (*base == 0) {
		return FALSE;
	}
	for (; *base != 0 && k + 1 < max; base++) {
		char c = *base;

		if (c >= 'a' && c <= 'z') {
			c = (char)(c - 'a' + 'A');
		}
		out[k++] = c;
	}
	out[k] = 0;
	return TRUE;
}

static void
wlan_tftp_u32(uint8_t *p, uint32_t *n, uint32_t v)
{
	char tmp[12];
	int l = 0;

	do {
		tmp[l++] = (char)('0' + v % 10);
		v /= 10;
	} while (v != 0);
	while (l > 0) {
		p[(*n)++] = (uint8_t)tmp[--l];
	}
}

/* Echo one option name (NUL-terminated) into the OACK packet. */
static void
wlan_tftp_key(uint8_t *p, uint32_t *n, const char *k)
{
	while (*k != 0) {
		p[(*n)++] = (uint8_t)*k++;
	}
	p[(*n)++] = 0;
}

/*
 * The modem's TFTP client demands the tqftpserv layout, with timeoutms and
 * wsize always present: blksize, timeoutms, tsize, wsize, rsize, seek.
 */
static void
wlan_tftp_oack(struct tftp_sess *s)
{
	uint32_t n = 2;

	t_pkt[0] = 0;
	t_pkt[1] = TFTP_OACK;
	wlan_tftp_key(t_pkt, &n, "blksize");
	wlan_tftp_u32(t_pkt, &n, s->blk);
	t_pkt[n++] = 0;
	if (s->has_timeout) {
		wlan_tftp_key(t_pkt, &n, "timeoutms");
		wlan_tftp_u32(t_pkt, &n, s->timeout);
		t_pkt[n++] = 0;
	}
	if (s->has_tsize) {
		wlan_tftp_key(t_pkt, &n, "tsize");
		wlan_tftp_u32(t_pkt, &n, s->write ? 0 : s->size);
		t_pkt[n++] = 0;
	}
	if (s->has_wsize) {
		wlan_tftp_key(t_pkt, &n, "wsize");
		wlan_tftp_u32(t_pkt, &n, s->wsize);
		t_pkt[n++] = 0;
	}
	if (s->has_rsize && s->rsize != 0) {
		wlan_tftp_key(t_pkt, &n, "rsize");
		wlan_tftp_u32(t_pkt, &n, s->rsize);
		t_pkt[n++] = 0;
	}
	if (s->has_seek) {
		wlan_tftp_key(t_pkt, &n, "seek");
		wlan_tftp_u32(t_pkt, &n, s->seek);
		t_pkt[n++] = 0;
	}
	if (t_pkt[2] != 'b') {
		/* An offset-2 garbage byte broke every OACK before 0742. */
		printf("SWEET WLAN: tftp oack bad first byte %x\n", t_pkt[2]);
	}
	wlan_tftp_reply(s, n);
}

static void
wlan_tftp_req(uint32_t node, uint32_t port, const uint8_t *d, uint32_t len)
{
	struct tftp_sess *s = NULL;
	char path[96], name[13];
	uint32_t o = 2;
	boolean_t opts = FALSE;
	uint16_t op;

	if (len < 4) {
		return;
	}
	op = (uint16_t)((d[0] << 8) | d[1]);
	if (op != TFTP_RRQ && op != TFTP_WRQ) {
		/*
		 * Some clients ACK the OACK to the well-known port instead
		 * of the transfer port; route it to the matching session.
		 */
		for (unsigned i = 0; i < TFTP_MAX_SESS; i++) {
			if (t_sess[i].used && t_sess[i].node == node &&
			    t_sess[i].rport == port) {
				printf("SWEET WLAN: tftp op %u block %u at "
				    "server port, routed to %x\n", op,
				    len >= 4 ? (d[2] << 8) | d[3] : 0,
				    t_sess[i].port);
				wlan_tftp_sess_rx(t_sess[i].port, port, d, len);
				return;
			}
		}
		if (len >= 4) {
			printf("SWEET WLAN: tftp op %u block %u at server port "
			    "from %x\n", op, (d[2] << 8) | d[3], port);
		}
		return;
	}
	{
		uint32_t i = 0;

		while (o < len && d[o] != 0 && i + 1 < sizeof(path)) {
			path[i++] = (char)d[o++];
		}
		path[i] = 0;
		o++;                            /* NUL */
		while (o < len && d[o] != 0) {
			o++;                    /* transfer mode */
		}
		o++;
	}
	if (!wlan_tftp_fname(path, name, sizeof(name))) {
		return;
	}
	{
		struct tftp_sess *oldest = NULL;

		for (unsigned i = 0; i < TFTP_MAX_SESS; i++) {
			/*
			 * A retrying client reuses its own slot, then the
			 * first free one; when every slot is busy the oldest
			 * transfer is evicted (as tqftpserv does).
			 */
			if (t_sess[i].used && t_sess[i].node == node &&
			    t_sess[i].rport == port) {
				s = &t_sess[i];
				break;
			}
			if (!t_sess[i].used && s == NULL) {
				s = &t_sess[i];
			}
			if (t_sess[i].used && (oldest == NULL ||
			    t_sess[i].seq < oldest->seq)) {
				oldest = &t_sess[i];
			}
		}
		if (s == NULL) {
			s = oldest;
		}
	}
	if (s == NULL) {
		printf("SWEET WLAN: tftp no free session for %s\n", name);
		return;
	}
	if (s->used) {
		printf("SWEET WLAN: tftp evict %s port %x\n", s->name, s->port);
	}
	wlan_tftp_free_ram(s);
	memset(s, 0, sizeof(*s));
	s->seq = ++t_seq;
	s->last_ms = g_ms;
	s->node = node;
	s->rport = port;
	s->port = PORT_SESS_BASE + (uint32_t)(s - t_sess);
	memcpy(s->name, name, sizeof(s->name));
	{
		unsigned k = 0;

		while (path[k] != 0 && k + 1 < sizeof(s->path)) {
			s->path[k] = path[k];
			k++;
		}
		s->path[k] = 0;
	}
	s->blk = 512;
	while (o + 1 < len) {
		char key[24];
		uint32_t i = 0, v = 0;

		while (o < len && d[o] != 0 && i + 1 < sizeof(key)) {
			key[i++] = (char)d[o++];
		}
		key[i] = 0;
		o++;
		while (o < len && d[o] != 0) {
			if (d[o] >= '0' && d[o] <= '9') {
				v = v * 10 + (uint32_t)(d[o] - '0');
			}
			o++;
		}
		o++;
		if (key[0] == 0) {
			break;
		}
		opts = TRUE;
		if (strcasecmp(key, "blksize") == 0 && v >= 8 && v <= TFTP_BLK) {
			s->blk = v;		} else if (strcasecmp(key, "wsize") == 0 && v >= 1 && v <= 64) {
			s->wsize = v;
			s->has_wsize = TRUE;
		} else if (strcasecmp(key, "timeoutms") == 0 && v >= 1) {
			s->timeout = v;
			s->has_timeout = TRUE;
		} else if (strcasecmp(key, "tsize") == 0) {
			s->has_tsize = TRUE;
		} else if (strcasecmp(key, "rsize") == 0 && v >= 1) {
			s->rsize = v;
			s->has_rsize = TRUE;
		} else if (strcasecmp(key, "seek") == 0) {
			s->seek = v;
			s->has_seek = TRUE;
		}
	}
	printf("SWEET WLAN: tftp asked blk %u wsize %u rsize %u\n", s->blk,
	    s->wsize, s->rsize);
	/*
	 * 0750: back to 448 (packet ~484, known to reach the client) while
	 * testing the one-window-per-closing-ACK flow; 7680 DATA never
	 * reached the client and 4096/1024 were only tried with the old
	 * ACK-multiplying window.
	 */
	/*
	 * 0724: Modem grants 2080-byte GLINK RX intents (run540 confirmed id 1d).
	 * 1472 B DATA + 4 TFTP + 24 QRTR + 16 GLINK = 1516 B, cutting WLANMDSP.MBN
	 * from 8616 blocks to 2622 blocks while fitting comfortably in 2080 B intents.
	 */
	if (s->blk > 1472) {
		s->blk = 1472;
	}
	/*
	 * 0726: Modem only grants two GLINK RX intents >= 1508 B (id 1d 2080 B
	 * and id 1e 1508 B). With wsize=10, block 3 stalls on "glink no intent",
	 * the modem waits for all 10 blocks, never ACKs, and hits SSR FATAL.
	 * Cap wsize=1 so OACK negotiates 1 block per ACK (RFC 7440).
	 */
	if (s->wsize > 1) {
		s->wsize = 1;
	}
	/*
	 * Each DATA also carries a GLINK data header (8 B), a QRTR header
	 * (~24 B) and the 4-byte TFTP header, and the modem only accepts a
	 * packet that fits an RX intent it granted. If those intents are
	 * smaller than the requested block, negotiate a block that fits
	 * (RFC 2347 allows lowering it) instead of dropping every DATA.
	 */
	if (g_max_intent_size > 512) {
		uint32_t fit = (g_max_intent_size - 128) & ~7u;

		if (fit < 512) {
			fit = 512;
		}
		if (s->blk > fit) {
			s->blk = fit;
		}
	}
	if (op == TFTP_WRQ) {
		unsigned k = 0;

		/*
		 * The modem's server check writes /readwrite/server_check.txt
		 * and expects it to stick; keep those writes in RAM and never
		 * touch the phone's storage.
		 */
		if (strncmp(path, "/readwrite/", 11) != 0) {
			printf("SWEET WLAN: tftp WRQ %s refused\n", name);
			s->used = TRUE;
			wlan_tftp_error(s, 2, "read only");
			s->used = FALSE;
			return;
		}
		t_wr_len = 0;
		memset(t_wr, 0, sizeof(t_wr));
		while (path[k] != 0 && k + 1 < sizeof(t_wr_name)) {
			t_wr_name[k] = path[k];
			k++;
		}
		t_wr_name[k] = 0;
		s->write = TRUE;
		s->used = TRUE;
		printf("SWEET WLAN: tftp WRQ %s accepted\n", path);
		if (opts) {
			wlan_tftp_oack(s);
		} else {
			t_pkt[0] = 0;
			t_pkt[1] = TFTP_ACK;
			t_pkt[2] = 0;
			t_pkt[3] = 0;
			wlan_tftp_reply(s, 4);
		}
		return;
	}
	{
		if (strcmp(path, t_wr_name) == 0 && t_wr_len != 0) {
			s->wr_src = TRUE;
			s->size = t_wr_len;
		} else {
			int r = lavender_modem_fw_size(name, &s->size);

			if (r != 0) {
				printf("SWEET WLAN: tftp RRQ %s not found (%d)\n",
				    name, r);
				s->used = TRUE;
				wlan_tftp_error(s, 1, "not found");
				s->used = FALSE;
				return;
			}
			/*
			 * 0728/0731: Serve firmware from the persistent RAM cache when
			 * pre-warmed (0 ms OACK, survives RRQ retries/evictions). On a
			 * miss, read into RAM once and pin large firmware (>= 64 KiB)
			 * into t_cache_* if empty so retries never re-read eMMC.
			 */
			if (t_cache_ram != NULL && strcmp(t_cache_name, s->name) == 0 &&
			    t_cache_len == s->size) {
				s->ram = t_cache_ram;
				s->ram_len = t_cache_len;
				printf("SWEET WLAN: tftp %s hit RAM cache (%u bytes)\n",
				    s->name, s->ram_len);
			} else if (s->size > 0 && s->size <= (8u << 20)) {
				vm_offset_t rva = 0;
				if (kmem_alloc(kernel_map, &rva, (vm_size_t)round_page(s->size),
				    KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
					int rd = lavender_modem_fw_read(s->name, 0, (void *)rva, s->size);
					if (rd == (int)s->size) {
						s->ram = (uint8_t *)rva;
						s->ram_len = s->size;
						if (t_cache_ram == NULL && s->size >= 65536u) {
							strlcpy(t_cache_name, s->name, sizeof(t_cache_name));
							t_cache_ram = (uint8_t *)rva;
							t_cache_len = s->size;
						}
						printf("SWEET WLAN: tftp %s cached %u bytes in RAM\n",
						    s->name, s->ram_len);
					} else {
						kmem_free(kernel_map, rva, (vm_size_t)round_page(s->size));
					}
				}
			}
		}
	}
	s->used = TRUE;
	printf("SWEET WLAN: tftp RRQ %s (%u bytes, blk %u%s) port %x\n",
	    s->name, s->size, s->blk, opts ? ", oack" : "", s->port);
	if (opts) {
		printf("SWEET WLAN: tftp opts blk %u rsize %u wsize %u tmo "
		    "%u tsize %u seek %u\n", s->blk, s->rsize, s->wsize,
		    s->timeout, s->has_tsize, s->seek);
		wlan_tftp_oack(s);
		/*
		 * Wait for ACK 0 before the first block (as tqftpserv does).
		 * A window sent before the ACK left a queued block that made
		 * the post-ACK retransmission miss the client's 1 s timeout
		 * by a few ms, so it never accepted block 1 (0746 boot).
		 */
	} else {
		wlan_tftp_data(s, 1);
	}
}

static void
wlan_tftp_sess_rx(uint32_t port, uint32_t src_port, const uint8_t *d,
    uint32_t len)
{
	struct tftp_sess *s = NULL;
	uint16_t op, block;

	for (unsigned i = 0; i < TFTP_MAX_SESS; i++) {
		if (t_sess[i].used && t_sess[i].port == port) {
			s = &t_sess[i];
			break;
		}
	}
	if (s == NULL || len < 4) {
		return;
	}
	/*
	 * TFTP ties the reply to the client's TID; if the eloader moved to
	 * a new socket after the OACK, follow it instead of answering the
	 * RRQ source port forever.
	 */
	if (src_port != s->rport) {
		printf("SWEET WLAN: tftp %s client port %x -> %x\n",
		    s->name, s->rport, src_port);
		s->rport = src_port;
	}
	s->last_ms = g_ms;
	op = (uint16_t)((d[0] << 8) | d[1]);
	block = (uint16_t)((d[2] << 8) | d[3]);
	switch (op) {
	case TFTP_ACK:
		if (s->write) {
			break;
		}
		if (block <= 20 || (block % 100) == 0) {
			printf("SWEET WLAN: tftp %s ack %u (sent %u)\n",
			    s->name, block, s->sent);
		}
		if (block >= s->last_ack) {
			s->last_ack = block;    /* never move backwards */
		}
		if (block == 0) {
			wlan_tftp_window(s, 1);
		} else if (block >= s->sent) {
			/*
			 * 0750: only the ACK that closes the window starts
			 * the next one. Sending a fresh 10-block window for
			 * every intermediate ACK multiplied the traffic by
			 * wsize, filled the intents and stalled the link
			 * (0748 died at ~block 800); the timer covers holes.
			 */
			if (q_pending_len != 0 && q_pending_dport == s->port) {
				q_pending_len = 0;
			}
			if (s->last) {
				printf("SWEET WLAN: tftp %s done (%u bytes)\n",
				    s->name, s->size);
				wlan_tftp_free_ram(s);
				s->used = FALSE;
			} else {
				wlan_tftp_window(s, s->sent + 1);
			}
		}
		break;
	case TFTP_DATA:
		if (!s->write) {
			break;
		}
		{
			uint32_t n = len - 4;

			if (t_wr_len + n <= sizeof(t_wr)) {
				memcpy(t_wr + t_wr_len, d + 4, n);
				t_wr_len += n;
			}
			s->sent = block;
			t_pkt[0] = 0;
			t_pkt[1] = TFTP_ACK;
			t_pkt[2] = (uint8_t)(block >> 8);
			t_pkt[3] = (uint8_t)block;
			wlan_tftp_reply(s, 4);
			if (n < s->blk) {
				printf("SWEET WLAN: tftp %s got %u bytes\n",
				    s->path, t_wr_len);
				s->used = FALSE;
			}
		}
		break;
	case TFTP_ERROR:
		printf("SWEET WLAN: tftp %s peer error %u\n", s->name, block);
		wlan_tftp_free_ram(s);
		s->used = FALSE;
		break;
	default:
		break;
	}
}

/*
 * TFTP retransmission timer: if a transfer has been silent for 1.5 s,
 * resend the window from the last acknowledged block. Without this a
 * lost ACK or a transient FIFO stall parks the download forever (0747
 * stalled at block 800 and never asked again).
 */
static void
wlan_tftp_tick(uint32_t ms)
{
	for (unsigned i = 0; i < TFTP_MAX_SESS; i++) {
		struct tftp_sess *s = &t_sess[i];

		if (!s->used || s->write || s->sent == 0) {
			continue;       /* waiting for ACK 0: do not send early */
		}
		/*
		 * 0724: Wait 1500 loop ticks (~1.8 s), not 100 (~120 ms); 100 ticks
		 * flooded resends on any brief modem pause and exhausted all 30 GLINK intents.
		 */
		if (ms - s->last_ms < 1500) {
			continue;
		}
		s->last_ms = ms;
		printf("SWEET WLAN: tftp %s stall at %u (ack %u), resend\n",
		    s->name, s->sent, s->last_ack);
		wlan_tftp_window(s, s->last_ack + 1);
	}
}

/* --- F2 step 5b: rmtfs (EFS partitions over QRTR, writes to RAM) --------- */

static const struct {
	const char *path, *part;
} rmtfs_map[4] = {
	{ "/boot/modem_fs1", "modemst1" },
	{ "/boot/modem_fs2", "modemst2" },
	{ "/boot/modem_fsc", "fsc" },
	{ "/boot/modem_fsg", "fsg" },
};

static struct {
	boolean_t open;
	char part[16];
} rmtfs_caller[4];
static uint64_t rmtfs_stage_pa;
static uint32_t rmtfs_stage_size;

static const uint8_t *wlan_qm_find(const uint8_t *d, uint32_t len,
    uint8_t type, uint16_t *tlen);

static void
wlan_rmtfs_send(uint32_t node, uint32_t port, uint16_t txn, uint16_t msg,
    boolean_t ok, uint8_t type, const void *opt, uint16_t optlen)
{
	uint8_t r[64];
	uint16_t n = 7, zero = 0, one = 1, four = 4;

	r[0] = QMI_RESP;
	memcpy(r + 1, &txn, 2);
	memcpy(r + 3, &msg, 2);
	r[n] = 2;
	memcpy(r + n + 1, &four, 2);
	memcpy(r + n + 3, ok ? &zero : &one, 2);
	memcpy(r + n + 5, ok ? &zero : &one, 2);
	n += 7;
	if (ok && opt != NULL && optlen <= 16) {
		uint16_t l = optlen;

		r[n] = type;
		memcpy(r + n + 1, &l, 2);
		memcpy(r + n + 3, opt, optlen);
		n += 3 + optlen;
	}
	{
		uint16_t body = (uint16_t)(n - 7);

		memcpy(r + 5, &body, 2);
	}
	wlan_qrtr_send(QRTR_TYPE_DATA, PORT_RMTFS, node, port, r, n);
}

static uint32_t
wlan_qm_u32(const uint8_t *d, uint32_t len, uint8_t type, boolean_t *ok)
{
	uint16_t l = 0;
	const uint8_t *v = wlan_qm_find(d, len, type, &l);
	uint32_t x = 0;

	if (v == NULL || l < 4) {
		*ok = FALSE;
		return 0;
	}
	memcpy(&x, v, 4);
	return x;
}

static void
wlan_rmtfs_rx(uint32_t node, uint32_t port, const uint8_t *d, uint32_t len)
{
	uint16_t txn, msg, mlen;
	boolean_t ok = TRUE;

	if (len < 7 || d[0] != QMI_REQ) {
		return;
	}
	memcpy(&txn, d + 1, 2);
	memcpy(&msg, d + 3, 2);
	memcpy(&mlen, d + 5, 2);
	(void)mlen;
	switch (msg) {
	case 1: {                       /* OPEN: string path -> caller */
		uint16_t l = 0;
		const uint8_t *v = wlan_qm_find(d, len, 1, &l);
		char path[64];
		uint32_t caller = 4;

		memset(path, 0, sizeof(path));
		if (v != NULL) {
			memcpy(path, v, MIN((uint32_t)l,
			    (uint32_t)sizeof(path) - 1));
		}
		for (uint32_t k = 0; k < 4; k++) {
			if (strcmp(path, rmtfs_map[k].path) == 0) {
				caller = k;
			}
		}
		if (caller < 4) {
			uint32_t sz = 0;

			ok = lavender_modem_part_prepare(rmtfs_map[caller].part,
			    &sz) == 0;
			if (ok) {
				rmtfs_caller[caller].open = TRUE;
				memset(rmtfs_caller[caller].part, 0,
				    sizeof(rmtfs_caller[caller].part));
				memcpy(rmtfs_caller[caller].part,
				    rmtfs_map[caller].part,
				    strlen(rmtfs_map[caller].part));
			}
		}
		printf("SWEET WLAN: rmtfs open \"%s\" -> %s caller %u%s\n", path,
		    caller < 4 ? rmtfs_map[caller].part : "REJECTED", caller,
		    (caller < 4 && !ok) ? " FAILED" : "");
		wlan_rmtfs_send(node, port, txn, msg, ok && caller < 4, 0x10,
		    &caller, 4);
		break;
	}
	case 2: {                       /* CLOSE */
		uint32_t caller = wlan_qm_u32(d, len, 1, &ok);

		if (caller < 4) {
			rmtfs_caller[caller].open = FALSE;
		}
		printf("SWEET WLAN: rmtfs close caller %u\n", caller);
		wlan_rmtfs_send(node, port, txn, msg, ok, 0, NULL, 0);
		break;
	}
	case 3: {                       /* RW_IOVEC */
		uint32_t caller = wlan_qm_u32(d, len, 1, &ok);
		uint16_t l2 = 0, l3 = 0;
		const uint8_t *dir = wlan_qm_find(d, len, 2, &l2);
		const uint8_t *iov = wlan_qm_find(d, len, 3, &l3);
		uint32_t n = 0, total = 0, first = 0;

		ok = ok && dir != NULL && l2 >= 1 && iov != NULL && l3 >= 1 &&
		    l3 >= 1 + 12u * iov[0] && caller < 4 &&
		    rmtfs_caller[caller].open;
		n = ok ? iov[0] : 0;
		for (uint32_t k = 0; ok && k < n; k++) {
			uint32_t e[3], off, bytes, done = 0, buf_off;

			memcpy(e, iov + 1 + 12 * k, sizeof(e));
			off = e[0] * RMTFS_SECTOR;
			bytes = e[2] * RMTFS_SECTOR;
			/*
			 * e[1] is the absolute physical address inside the
			 * staging buffer the modem got from ALLOC_BUFF; the
			 * copy helper takes an offset into it.
			 */
			if (e[1] < rmtfs_stage_pa ||
			    (uint64_t)e[1] + bytes >
			    rmtfs_stage_pa + rmtfs_stage_size) {
				ok = FALSE;
				break;
			}
			buf_off = (uint32_t)((uint64_t)e[1] - rmtfs_stage_pa);
			if (k == 0) {
				first = e[0];
			}
			total += e[2];
			while (ok && done < bytes) {
				uint32_t n2 = MIN(bytes - done,
				    (uint32_t)sizeof(t_pkt));
				int r;

				if (dir[0] != 0) {
					r = lavender_modem_rmtfs_copy(
					    buf_off + done, t_pkt, n2, FALSE);
					if (r == (int)n2) {
						r = lavender_modem_part_write(
						    rmtfs_caller[caller].part,
						    off + done, t_pkt, n2);
					}
				} else {
					r = lavender_modem_part_read(
					    rmtfs_caller[caller].part,
					    off + done, t_pkt, n2);
					if (r == (int)n2) {
						r = lavender_modem_rmtfs_copy(
						    buf_off + done, t_pkt, n2,
						    TRUE);
					}
				}
				if (r != (int)n2) {
					ok = FALSE;
				}
				done += n2;
			}
		}
		printf("SWEET WLAN: rmtfs %s caller %u: %u entries, %u sectors "
		    "from %u: %s\n", dir != NULL && dir[0] ? "write" : "read",
		    caller, n, total, first, ok ? "ok" : "FAILED");
		wlan_rmtfs_send(node, port, txn, msg, ok, 0, NULL, 0);
		break;
	}
	case 4: {                       /* ALLOC_BUFF */
		uint32_t caller = wlan_qm_u32(d, len, 1, &ok);
		uint32_t size = wlan_qm_u32(d, len, 2, &ok);
		uint64_t pa = 0;
		uint32_t bsz = 0;

		ok = ok && lavender_modem_rmtfs_buf(&pa, &bsz) == 0 &&
		    size <= bsz;
		printf("SWEET WLAN: rmtfs alloc caller %u %u bytes -> %llx%s\n",
		    caller, size, (unsigned long long)pa, ok ? "" : " REFUSED");
		wlan_rmtfs_send(node, port, txn, msg, ok, 0x10, &pa, 8);
		break;
	}
	case 5: {                       /* GET_DEV_ERROR */
		uint32_t caller = wlan_qm_u32(d, len, 1, &ok);
		uint8_t status = 0;

		printf("SWEET WLAN: rmtfs dev-error caller %u\n", caller);
		wlan_rmtfs_send(node, port, txn, msg, ok, 0x10, &status, 1);
		break;
	}
	default:
		printf("SWEET WLAN: rmtfs unknown request %u (%u bytes)\n", msg,
		    len);
		break;
	}
}

/* --- F2 step 6: WLFW (QMI 0x45, host client) ---------------------------- */

#define WLFW_SVC          0x45
#define PORT_WLFW         0x4003
#define WLFW_CLIENT_ID    0x4b4e454cu
#define WLFW_MAX_DATA     6144u
#define WLFW_MSA_PA       0x85700000u
#define WLFW_MSA_SIZE     0x100000u
#define WLFW_PERM_RW      (0x4u | 0x2u)

#define WF_IND_REGISTER   0x20
#define WF_FW_READY_IND   0x21
#define WF_WLAN_MODE      0x22
#define WF_WLAN_CFG       0x23
#define WF_CAP            0x24
#define WF_BDF_DOWNLOAD   0x25
#define WF_CAL_REPORT     0x26
#define WF_MSA_READY_IND  0x2b
#define WF_MSA_INFO       0x2d
#define WF_MSA_READY      0x2e
#define WF_HOST_CAP       0x34

enum {
	WS_OFF, WS_IND, WS_HOST_CAP, WS_MSA_INFO, WS_MSA_READY, WS_CAP,
	WS_WAIT_MSA_IND, WS_BDF, WS_CAL, WS_WAIT_FW_READY, WS_READY,
	WS_WLAN_CFG, WS_WLAN_MODE, WS_MISSION, WS_FAILED
};

struct wlfw_reg {
	uint64_t addr;
	uint32_t size;
	boolean_t secure;
};

static struct {
	uint32_t node, port, txn, pending, state, board_id;
	boolean_t fw_ready, msa_ind, bdf_started, mission;
	uint8_t buf[7 + WLFW_MAX_DATA + 256];
	uint8_t bdf[0x40000];
	uint32_t bdf_len, bdf_off, bdf_seg;
	struct wlfw_reg reg[2];
	unsigned nreg;
} wf;

static const uint32_t wf_tgt_ce[12][5] = {
	{ 0, 2, 32, 2048, 0 }, { 1, 1, 32, 2048, 0 }, { 2, 1, 64, 2048, 0 }, { 3, 2, 32, 2048, 0 },
	{ 4, 2, 256, 256, 8 }, { 5, 2, 1024, 64, 8 }, { 6, 3, 32, 16384, 0 }, { 7, 4, 0, 0, 8 },
	{ 8, 1, 32, 2048, 0 }, { 9, 1, 32, 2048, 0 }, { 10, 1, 32, 2048, 0 }, { 11, 1, 32, 2048, 0 },
};
static const uint32_t wf_svc_ce[][3] = {
	{ 0x104, 2, 3 }, { 0x104, 1, 2 }, { 0x102, 2, 3 }, { 0x102, 1, 2 }, { 0x101, 2, 3 }, { 0x101, 1, 2 },
	{ 0x103, 2, 3 }, { 0x103, 1, 2 }, { 0x100, 2, 3 }, { 0x100, 1, 2 }, { 0x001, 2, 0 }, { 0x001, 1, 2 },
	{ 0xFE00, 2, 0 }, { 0xFE00, 1, 2 }, { 0x300, 2, 4 }, { 0x300, 1, 1 }, { 0xFE00, 2, 5 }, { 0x301, 1, 9 },
	{ 0x302, 1, 10 }, { 0x600, 1, 11 }, { 0, 0, 0 },
};
static const uint16_t wf_shadow[12][2] = {
	{ 0, 0x3C }, { 3, 0x3C }, { 4, 0x3C }, { 5, 0x3C }, { 7, 0x3C }, { 1, 0x40 },
	{ 2, 0x40 }, { 7, 0x40 }, { 8, 0x40 }, { 9, 0x40 }, { 10, 0x40 }, { 11, 0x40 },
};

static void wlan_mask_ce_spis(void);
static bool anoc2_smmu_identity(uint32_t sid, uint32_t mask, const char *name);
static bool ce_start(void);
static void w_rx_native(const uint8_t *p, uint32_t len);
static void w_assoc_mgmt_rx(const uint8_t *f, uint32_t flen);
static uint8_t api_scan_ssid[32], api_scan_ssid_len;
static void lavender_wifi_on_ready(void);

static const char *
wlfw_state(uint32_t st)
{
	static const char *names[] = {
		"off", "ind", "host-cap", "msa-info", "msa-ready", "cap", "wait-msa-ind",
		"bdf", "cal", "wait-fw-ready", "ready", "wlan-cfg", "wlan-mode", "mission", "failed"
	};

	return st < sizeof(names) / sizeof(names[0]) ? names[st] : "?";
}

static void
wlfw_tlv(uint8_t *b, uint32_t *n, uint8_t type, const void *v, uint16_t len)
{
	if (*n + 3 + len > 7 + WLFW_MAX_DATA + 256) {
		return;
	}
	b[*n] = type;
	memcpy(b + *n + 1, &len, 2);
	memcpy(b + *n + 3, v, len);
	*n += 3 + len;
}

static void
wlfw_request(uint16_t msg, uint32_t n, uint32_t next)
{
	uint16_t body = (uint16_t)(n - 7);

	wf.txn++;
	if (wf.txn == 0) {
		wf.txn = 1;
	}
	wf.buf[0] = QMI_REQ;
	memcpy(wf.buf + 1, &wf.txn, 2);
	memcpy(wf.buf + 3, &msg, 2);
	memcpy(wf.buf + 5, &body, 2);
	wf.pending = msg;
	wf.state = next;
	wlan_qrtr_send(QRTR_TYPE_DATA, PORT_WLFW, wf.node, wf.port, wf.buf, n);
}

static void
wlfw_array(uint8_t *b, uint32_t *n, uint8_t type, uint8_t cnt, const void *v, uint16_t len)
{
	uint16_t tl = (uint16_t)(1u + len);

	if (*n + 3u + tl > 7u + WLFW_MAX_DATA + 256u) {
		return;
	}
	b[*n] = type;
	memcpy(b + *n + 1, &tl, 2);
	b[*n + 3] = cnt;
	memcpy(b + *n + 4, v, len);
	*n += 3u + tl;
}

static void
wlfw_send_cfg(void)
{
	uint32_t n = 7;

	wlfw_array(wf.buf, &n, 0x11, 12, wf_tgt_ce, (uint16_t)sizeof(wf_tgt_ce));
	wlfw_array(wf.buf, &n, 0x12, (uint8_t)(sizeof(wf_svc_ce) / sizeof(wf_svc_ce[0])),
	    wf_svc_ce, (uint16_t)sizeof(wf_svc_ce));
	wlfw_array(wf.buf, &n, 0x13, 12, wf_shadow, (uint16_t)sizeof(wf_shadow));
	printf("SWEET WLAN: wlfw sending WLAN_CFG (12 CEs, 21 svc, 12 shadow)\n");
	wlfw_request(WF_WLAN_CFG, n, WS_WLAN_CFG);
}

static void
wlfw_fail(const char *why)
{
	printf("SWEET WLAN: wlfw FAIL %s in %s\n", why, wlfw_state(wf.state));
	wf.state = WS_FAILED;
	wf.pending = 0;
}

static void
wlfw_ind_register(void)
{
	uint8_t one = 1;
	uint32_t n = 7, id = WLFW_CLIENT_ID;

	wlfw_tlv(wf.buf, &n, 0x10, &one, 1);    /* fw_ready_enable */
	wlfw_tlv(wf.buf, &n, 0x13, &one, 1);    /* msa_ready_enable */
	wlfw_tlv(wf.buf, &n, 0x15, &id, 4);     /* client_id */
	printf("SWEET WLAN: wlfw ind-register to %u:%x\n", wf.node, wf.port);
	wlfw_request(WF_IND_REGISTER, n, WS_IND);
}

static boolean_t
wlfw_bdf_load(void)
{
	char name[16];
	uint32_t size = 0;

	if (wf.board_id < 0xff) {
		name[0] = 'B'; name[1] = 'D'; name[2] = 'W'; name[3] = 'L';
		name[4] = 'A'; name[5] = 'N'; name[6] = '.'; name[7] = 'B';
		name[8] = "0123456789ABCDEF"[(wf.board_id >> 4) & 0xf];
		name[9] = "0123456789ABCDEF"[wf.board_id & 0xf];
		name[10] = 0;
	} else if (wf.board_id > 0xff && wf.board_id <= 0xfff) {
		name[0] = 'B'; name[1] = 'D'; name[2] = 'W'; name[3] = 'L';
		name[4] = 'A'; name[5] = 'N'; name[6] = '.';
		name[7] = "0123456789ABCDEF"[(wf.board_id >> 8) & 0xf];
		name[8] = "0123456789ABCDEF"[(wf.board_id >> 4) & 0xf];
		name[9] = "0123456789ABCDEF"[wf.board_id & 0xf];
		name[10] = 0;
	} else {
		const char *d = "BDWLAN.BIN";
		unsigned i = 0;

		while (d[i] != 0) {
			name[i] = d[i];
			i++;
		}
		name[i] = 0;
	}
	if (lavender_modem_fw_size(name, &size) != 0) {
		const char *d = "BDWLAN.BIN";
		unsigned i = 0;

		printf("SWEET WLAN: wlfw %s missing, trying BDWLAN.BIN\n", name);
		while (d[i] != 0) {
			name[i] = d[i];
			i++;
		}
		name[i] = 0;
		if (lavender_modem_fw_size(name, &size) != 0) {
			return FALSE;
		}
	}
	if (size == 0 || size > sizeof(wf.bdf)) {
		printf("SWEET WLAN: wlfw %s has %u bytes\n", name, size);
		return FALSE;
	}
	if (lavender_modem_fw_read(name, 0, wf.bdf, size) != (int)size) {
		return FALSE;
	}
	wf.bdf_len = size;
	printf("SWEET WLAN: wlfw board id %x -> %s (%u bytes)\n",
	    wf.board_id, name, size);
	return TRUE;
}

static void
wlfw_bdf_next(void)
{
	uint8_t one = 1, zero = 0;
	uint32_t n = 7, zero32 = 0;
	uint32_t left = wf.bdf_len - wf.bdf_off;
	uint16_t len = (uint16_t)MIN(left, WLFW_MAX_DATA);
	uint8_t end = left <= WLFW_MAX_DATA;
	uint16_t tl = (uint16_t)(2 + len);

	wlfw_tlv(wf.buf, &n, 0x01, &one, 1);
	wlfw_tlv(wf.buf, &n, 0x10, &zero32, 4);         /* file_id */
	wlfw_tlv(wf.buf, &n, 0x11, &wf.bdf_len, 4);
	wlfw_tlv(wf.buf, &n, 0x12, &wf.bdf_seg, 4);
	wf.buf[n] = 0x13;
	memcpy(wf.buf + n + 1, &tl, 2);
	memcpy(wf.buf + n + 3, &len, 2);
	memcpy(wf.buf + n + 5, wf.bdf + wf.bdf_off, len);
	n += 5u + len;
	wlfw_tlv(wf.buf, &n, 0x14, &end, 1);
	wlfw_request(WF_BDF_DOWNLOAD, n, WS_BDF);
	(void)zero;
}

static void
wlfw_bdf_start(void)
{
	if (!wlfw_bdf_load()) {
		wlfw_fail("no board data");
		return;
	}
	wf.bdf_off = 0;
	wf.bdf_seg = 0;
	printf("SWEET WLAN: wlfw sending board data (%u bytes)\n", wf.bdf_len);
	wlfw_bdf_next();
}

static boolean_t
wlfw_msa_assign(unsigned k, boolean_t to_wlan)
{
	uint32_t hlos = 0x3, rw = WLFW_PERM_RW;
	uint32_t vm[3] = { 0x0f, 0x18, 0x19 };
	uint32_t perm[3] = { rw, rw, rw };
	unsigned cnt = wf.reg[k].secure ? 2 : 3;
	int r;

	if (to_wlan) {
		r = lavender_modem_assign((uint32_t)wf.reg[k].addr,
		    wf.reg[k].size, &hlos, 1, vm, perm, cnt);
	} else {
		r = lavender_modem_assign((uint32_t)wf.reg[k].addr,
		    wf.reg[k].size, vm, cnt, &hlos, &rw, 1);
	}
	printf("SWEET WLAN: wlfw msa %llx+%x %s: ret %d\n",
	    (unsigned long long)wf.reg[k].addr, wf.reg[k].size,
	    to_wlan ? "to WLAN" : "back to HLOS", r);
	return r == 0;
}

static void
wlfw_rx(uint32_t node, uint32_t port, const uint8_t *d, uint32_t len)
{
	uint16_t txn, msg, mlen;
	uint16_t l = 0, res = 1, err = 0;
	const uint8_t *t, *v;

	if (len < 7 || node != wf.node || port != wf.port ||
	    wf.state == WS_OFF || wf.state == WS_FAILED) {
		return;
	}
	memcpy(&txn, d + 1, 2);
	memcpy(&msg, d + 3, 2);
	memcpy(&mlen, d + 5, 2);
	t = d + 7;
	(void)mlen;

	if (d[0] == 4) {                        /* indication */
		if (msg == WF_MSA_READY_IND) {
			wf.msa_ind = TRUE;
			printf("SWEET WLAN: wlfw MSA ready indication%s\n",
			    wf.bdf_started ? " (ignored, BDF already started)" : "");
			if (wf.state == WS_WAIT_MSA_IND && !wf.bdf_started) {
				wf.bdf_started = TRUE;
				wlfw_bdf_start();
			}
		} else if (msg == WF_FW_READY_IND) {
			wf.fw_ready = TRUE;
			printf("SWEET WLAN: *** wlfw FW READY ***\n");
			if (wf.pending == 0) {
				wf.state = WS_READY;
				if (wlan_mode >= 4) {
					wlfw_send_cfg();
				}
			}
		} else {
			printf("SWEET WLAN: wlfw indication %x (%u bytes)\n",
			    msg, len);
		}
		return;
	}
	if (msg != wf.pending || txn != wf.txn) {
		printf("SWEET WLAN: wlfw unexpected %x txn %u (want %x/%u)\n",
		    msg, txn, wf.pending, wf.txn);
		return;
	}
	wf.pending = 0;
	v = wlan_qm_find(d, len, 2, &l);
	if (v != NULL && l >= 4) {
		memcpy(&res, v, 2);
		memcpy(&err, v + 2, 2);
	}
	switch (msg) {
	case WF_IND_REGISTER: {
		uint64_t st = 0;

		v = wlan_qm_find(d, len, 0x10, &l);
		if (v != NULL && l >= 8) {
			memcpy(&st, v, 8);
		}
		printf("SWEET WLAN: wlfw ind-register result %u err %u "
		    "fw_status %llx\n", res, err, (unsigned long long)st);
		if (res != 0) {
			wlfw_fail("ind-register rejected");
		} else if (st & 2) {
			wf.state = WS_READY;
			wf.fw_ready = TRUE;
			printf("SWEET WLAN: *** wlfw already up ***\n");
			if (wlan_mode >= 4) {
				wlfw_send_cfg();
			}
		} else {
			/* SDM660 qcom,snoc-host-cap-8bit-quirk: TLV 0x10 is 1-byte u8 (0) */
			uint8_t zero8 = 0;
			uint32_t n = 7;

			wlfw_tlv(wf.buf, &n, 0x10, &zero8, 1);
			wlfw_request(WF_HOST_CAP, n, WS_HOST_CAP);
		}
		break;
	}
	case WF_HOST_CAP: {
		uint32_t n = 7, size = WLFW_MSA_SIZE;
		uint64_t pa = WLFW_MSA_PA;

		printf("SWEET WLAN: wlfw host-cap (8bit) result %u err %u (non-fatal)\n",
		    res, err);
		wlfw_tlv(wf.buf, &n, 0x01, &pa, 8);
		wlfw_tlv(wf.buf, &n, 0x02, &size, 4);
		wlfw_request(WF_MSA_INFO, n, WS_MSA_INFO);
		break;
	}
	case WF_MSA_INFO: {
		unsigned cnt;
		unsigned k;

		v = wlan_qm_find(d, len, 0x03, &l);
		cnt = v != NULL && l >= 1 ? v[0] : 0;
		if (res != 0 || v == NULL || cnt > 2 || l < 1 + 13 * cnt) {
			wlfw_fail("msa-info rejected");
			break;
		}
		wf.nreg = cnt;
		for (k = 0; k < cnt; k++) {
			memcpy(&wf.reg[k].addr, v + 1 + 13 * k, 8);
			memcpy(&wf.reg[k].size, v + 9 + 13 * k, 4);
			wf.reg[k].secure = v[13 + 13 * k] != 0;
			printf("SWEET WLAN: wlfw msa %u: %llx+%x secure %u\n",
			    k, (unsigned long long)wf.reg[k].addr,
			    wf.reg[k].size, wf.reg[k].secure);
			if (wf.reg[k].size == 0 ||
			    wf.reg[k].size > WLFW_MSA_SIZE ||
			    wf.reg[k].addr < WLFW_MSA_PA ||
			    wf.reg[k].addr - WLFW_MSA_PA >
			    WLFW_MSA_SIZE - wf.reg[k].size) {
				wlfw_fail("msa region out of range");
				return;
			}
		}
		for (k = 0; k < cnt; k++) {
			if (!wlfw_msa_assign(k, TRUE)) {
				wlfw_fail("msa assign failed");
				return;
			}
		}
		wlfw_request(WF_MSA_READY, 7, WS_MSA_READY);
		break;
	}
	case WF_MSA_READY:
		printf("SWEET WLAN: wlfw msa-ready result %u err %u\n", res, err);
		if (res != 0) {
			wlfw_fail("msa-ready rejected");
		} else {
			wlfw_request(WF_CAP, 7, WS_CAP);
		}
		break;
	case WF_CAP:
		if (res != 0) {
			wlfw_fail("cap rejected");
			break;
		}
		wf.board_id = 0xff;
		v = wlan_qm_find(d, len, 0x11, &l);
		if (v != NULL && l >= 4) {
			memcpy(&wf.board_id, v, 4);
		}
		printf("SWEET WLAN: wlfw cap board_id %x (no-msa-ready-indicator -> BDF now)\n",
		    wf.board_id);
		wf.state = WS_WAIT_MSA_IND;
		if (!wf.bdf_started) {
			wf.bdf_started = TRUE;
			wlfw_bdf_start();
		}
		break;
	case WF_BDF_DOWNLOAD: {
		uint32_t left = wf.bdf_len - wf.bdf_off;
		uint32_t seg = MIN(left, WLFW_MAX_DATA);
		boolean_t end = wf.bdf_off + seg >= wf.bdf_len;

		if (res != 0 && !end) {
			wlfw_fail("bdf segment rejected");
			break;
		}
		wf.bdf_off += seg;
		wf.bdf_seg++;
		if (!end) {
			wlfw_bdf_next();
			break;
		}
		printf("SWEET WLAN: wlfw board data sent in %u segments\n",
		    wf.bdf_seg);
		{
			uint8_t zero = 0;
			uint32_t n = 7;

			wlfw_tlv(wf.buf, &n, 0x01, &zero, 1);
			wlfw_request(WF_CAL_REPORT, n, WS_CAL);
		}
		break;
	}
	case WF_CAL_REPORT:
		printf("SWEET WLAN: wlfw cal-report result %u err %u\n", res,
		    err);
		if (res != 0) {
			wlfw_fail("cal-report rejected");
		} else {
			wf.state = wf.fw_ready ? WS_READY : WS_WAIT_FW_READY;
			if (wf.fw_ready && wlan_mode >= 4) {
				wlfw_send_cfg();
			}
		}
		break;
	case WF_WLAN_CFG:
		printf("SWEET WLAN: wlfw wlan-cfg result %u err %u\n", res, err);
		if (res != 0) {
			wlfw_fail("wlan-cfg rejected");
		} else {
			uint32_t mode = 0, n = 7;
			uint8_t dbg = 0;

			wlfw_tlv(wf.buf, &n, 0x01, &mode, 4);   /* mission mode = 0 */
			wlfw_tlv(wf.buf, &n, 0x10, &dbg, 1);    /* hw_debug = 0 */
			wlfw_request(WF_WLAN_MODE, n, WS_WLAN_MODE);
		}
		break;
	case WF_WLAN_MODE:
		printf("SWEET WLAN: wlfw wlan-mode mission result %u err %u\n", res, err);
		if (res != 0) {
			wlfw_fail("wlan-mode rejected");
		} else {
			wf.mission = TRUE;
			wf.state = WS_MISSION;
			printf("SWEET WLAN: *** WLAN ON (mission mode) ***\n");
			wlan_mask_ce_spis();
			wlan_wait(100);
			(void)anoc2_smmu_identity(WLAN_SID, WLAN_SID_MASK, "wlan");
			(void)ce_start();
		}
		break;
	default:
		printf("SWEET WLAN: wlfw response %x (%u bytes)\n", msg, len);
		break;
	}
}

static void
wlfw_start(uint32_t node, uint32_t port)
{
	wf.node = node;
	wf.port = port;
	wf.txn = 0;
	wf.pending = 0;
	wf.msa_ind = FALSE;
	wf.fw_ready = FALSE;
	wf.bdf_started = FALSE;
	wf.mission = FALSE;
	wf.state = WS_OFF;
	printf("SWEET WLAN: *** WLFW service at %u:%x ***\n", node, port);
	wlfw_ind_register();
}

/* --- F2 step 4: QMI servreg-locator (pd-mapper) ------------------------- */

#define PORT_PDM  0x4001

struct qmsg {
	uint8_t b[512];
	uint32_t n;
};

static boolean_t q_announced;
static unsigned pd_reqs;

static void
wlan_qm_init(struct qmsg *m, uint16_t txn, uint16_t msg)
{
	m->b[0] = QMI_RESP;
	memcpy(m->b + 1, &txn, 2);
	memcpy(m->b + 3, &msg, 2);
	m->n = 7;
}

static void
wlan_qm_tlv(struct qmsg *m, uint8_t type, const void *v, uint16_t len)
{
	if (m->n + 3 + len > sizeof(m->b)) {
		return;
	}
	m->b[m->n] = type;
	memcpy(m->b + m->n + 1, &len, 2);
	memcpy(m->b + m->n + 3, v, len);
	m->n += 3 + len;
}

static void
wlan_qm_result(struct qmsg *m, boolean_t ok)
{
	uint16_t r[2] = { (uint16_t)(ok ? 0 : 1), (uint16_t)(ok ? 0 : 1) };

	wlan_qm_tlv(m, 2, r, 4);
}

static const uint8_t *
wlan_qm_find(const uint8_t *d, uint32_t len, uint8_t type, uint16_t *tlen)
{
	uint32_t o = 7;

	while (o + 3 <= len) {
		uint16_t l;

		memcpy(&l, d + o + 1, 2);
		if (o + 3 + l > len) {
			break;
		}
		if (d[o] == type) {
			*tlen = l;
			return d + o + 3;
		}
		o += 3 + l;
	}
	return NULL;
}

static void
wlan_qm_string(const uint8_t *d, uint32_t len, uint8_t type, char *out,
    size_t max)
{
	uint16_t l = 0;
	const uint8_t *v = wlan_qm_find(d, len, type, &l);

	out[0] = 0;
	if (v != NULL) {
		l = (uint16_t)MIN((size_t)l, max - 1);
		memcpy(out, v, l);
		out[l] = 0;
	}
}

static void
wlan_qm_send(struct qmsg *m, uint32_t src_port, uint32_t node, uint32_t port)
{
	uint16_t l = (uint16_t)(m->n - 7);

	memcpy(m->b + 5, &l, 2);
	wlan_qrtr_send(QRTR_TYPE_DATA, src_port, node, port, m->b, m->n);
}

static boolean_t
wlan_streq(const char *a, const char *b)
{
	while (*a != 0 && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static void
wlan_pdm_rx(uint32_t node, uint32_t port, uint16_t txn, uint16_t msg,
    const uint8_t *d, uint32_t len)
{
	static const struct {
		const char *svc, *domain;
		uint32_t inst;
	} map[] = {
		/*
		 * Same table as bergamota boot 43: pddump_disabled and
		 * pdr_enabled must answer 0 domains, or the modem's PDR
		 * never asks for kernel/elf_loader (and never starts the
		 * WLAN PD).
		 */
		{ "tms/servreg",       "msm/modem/root_pd", 180 },
		{ "kernel/elf_loader", "msm/modem/wlan_pd", 180 },
		{ "tms/servreg",       "msm/modem/wlan_pd", 180 },
		{ "wlan/fw",           "msm/modem/wlan_pd", 180 },
		{ "avs/audio",         "msm/adsp/audio_pd", 74 },
	};
	struct qmsg m;
	char name[80];
	uint8_t list[256];
	uint32_t n = 1, cnt = 0;

	wlan_qm_init(&m, txn, msg);
	if (msg != 0x21) {
		printf("SWEET WLAN: pd-mapper msg %x (ack)\n", msg);
		wlan_qm_result(&m, TRUE);
		wlan_qm_send(&m, PORT_PDM, node, port);
		return;
	}
	printf("SWEET WLAN: pd-mapper raw %02x %02x %02x %02x %02x %02x "
	    "%02x %02x %02x %02x %02x %02x %02x %02x len %u\n", d[0], d[1],
	    d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11],
	    d[12], d[13], len);
	wlan_qm_string(d, len, 1, name, sizeof(name));
	for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if (wlan_streq(map[i].svc, name)) {
			uint32_t dl = 0, inst = map[i].inst, zero = 0;

			while (map[i].domain[dl] != 0) {
				dl++;
			}
			if (n + dl + 10 > sizeof(list)) {
				break;
			}
			list[n++] = (uint8_t)dl;
			memcpy(list + n, map[i].domain, dl);
			n += dl;
			memcpy(list + n, &inst, 4);
			n += 4;
			list[n++] = 0;          /* service_data_valid */
			memcpy(list + n, &zero, 4);
			n += 4;
			cnt++;
		}
	}
	/*
	 * servreg_loc_get_domain_list_resp_ei as bergamota 1115 sends it:
	 * TLV 0x10 u16 total_domains, TLV 0x11 u16 db_revision, TLV 0x12
	 * [u8 count][entries]. No QMI_OPT_FLAG prefixes: the 0720 "validity
	 * byte" was added while rmtfs was still missing and broke the parser.
	 */
	list[0] = (uint8_t)cnt;
	wlan_qm_result(&m, TRUE);
	{
		uint8_t t16[2] = { (uint8_t)(cnt & 0xff),
		    (uint8_t)(cnt >> 8) };
		uint8_t t17[2] = { 1, 0 };

		wlan_qm_tlv(&m, 0x10, t16, sizeof(t16));
		wlan_qm_tlv(&m, 0x11, t17, sizeof(t17));
	}
	if (cnt != 0) {
		wlan_qm_tlv(&m, 0x12, list, (uint16_t)n);
	}
	wlan_qm_send(&m, PORT_PDM, node, port);
	pd_reqs++;
	printf("SWEET WLAN: pd-mapper \"%s\" -> %u domain(s)\n", name, cnt);
}

static void
wlan_svc_announce(void)
{
	struct qrtr_ctrl c = { QRTR_TYPE_NEW_SERVER, 0x40, 0x101,
	    QRTR_NODE_APPS, PORT_PDM };
	struct qrtr_ctrl t = { QRTR_TYPE_NEW_SERVER, TFTP_SVC, 1,
	    QRTR_NODE_APPS, PORT_TFTP };
	struct qrtr_ctrl r = { QRTR_TYPE_NEW_SERVER, RMTFS_SVC, 1,
	    QRTR_NODE_APPS, PORT_RMTFS };
	uint64_t pa = 0;
	uint32_t bsz = 0;

	wlan_qrtr_send(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, q_modem_node,
	    QRTR_PORT_CTRL, &c, sizeof(c));
	printf("SWEET WLAN: announced pd-mapper 0x40:0x101 port %x\n",
	    PORT_PDM);
	wlan_qrtr_send(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, q_modem_node,
	    QRTR_PORT_CTRL, &t, sizeof(t));
	printf("SWEET WLAN: announced tftp %u:1 port %x\n", TFTP_SVC,
	    PORT_TFTP);
	if (lavender_modem_rmtfs_buf(&pa, &bsz) == 0) {
		rmtfs_stage_pa = pa;
		rmtfs_stage_size = bsz;
		printf("SWEET WLAN: rmtfs buffer ready at %08llx\n",
		    (unsigned long long)pa);
	} else {
		rmtfs_stage_pa = 0;
		rmtfs_stage_size = 0;
		printf("SWEET WLAN: rmtfs buffer unavailable\n");
	}
	wlan_qrtr_send(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, q_modem_node,
	    QRTR_PORT_CTRL, &r, sizeof(r));
	printf("SWEET WLAN: announced rmtfs %u:1 port %x\n", RMTFS_SVC,
	    PORT_RMTFS);
}


/* --- 0748: Cellular Stage 1 (QMI DMS/UIM/NAS/WDS) + /dev/lavender-cell ----
 * Reuses the live MPSS QRTR/GLINK transport to query SIM, IMEI, carrier, and
 * signal strength via standard 1:1 Qualcomm QMI services, and exposes a
 * /dev/lavender-cell AT/QMI translator bridge for iOS CommCenter.
 */
#define QMI_SVC_WDS       0x01u
#define QMI_SVC_DMS       0x02u
#define QMI_SVC_NAS       0x03u
#define QMI_SVC_UIM       0x0bu
#define QMI_SVC_IPA       0x31u

#define PORT_CELL_DMS     0x4010u
#define PORT_CELL_UIM     0x4011u
#define PORT_CELL_NAS     0x4012u
#define PORT_CELL_WDS     0x4013u
#define PORT_CELL_IPA     0x4014u

static struct {
	uint32_t dms_node, dms_port;
	uint32_t uim_node, uim_port;
	uint32_t nas_node, nas_port;
	uint32_t wds_node, wds_port;
	uint32_t ipa_node, ipa_port;
	uint16_t txn;
	boolean_t cdev_ready;
	boolean_t pdp_attached;
	boolean_t ipa_ready;
	ifnet_t pdp_ifp;
	char mfr[32];
	char model[32];
	char imei[32];
	char carrier[48];
	uint8_t sim_state;      /* 0=absent, 1=present, 2=error */
	uint8_t reg_state;      /* 0=not reg, 1=registered */
	uint16_t mcc, mnc;
	int8_t rssi_dbm;
	uint32_t wds_handle;
	uint32_t ipv4_addr;     /* host order from QMI WDS TLV 0x1e */
	uint32_t ipv4_gw;       /* host order from QMI WDS TLV 0x20 */
	uint32_t ipv4_mask;     /* host order from QMI WDS TLV 0x21 */
	uint32_t ipv4_dns1;     /* host order from QMI WDS TLV 0x15 */
	uint32_t ipv4_dns2;     /* host order from QMI WDS TLV 0x16 */
	uint32_t pdp_mtu;
	boolean_t wds_starting;
	uint32_t last_poll_ms;
	char at_reply[256];
	uint32_t at_reply_len;
} cell_st;

static void
cell_qmi_send_tlv(uint32_t src_port, uint32_t node, uint32_t port,
    uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
	uint8_t pkt[128];
	uint16_t txn = ++cell_st.txn;

	if (port == 0 || (uint32_t)tlv_len + 7u > sizeof(pkt)) {
		return;
	}
	pkt[0] = QMI_REQ;
	memcpy(pkt + 1, &txn, 2);
	memcpy(pkt + 3, &msg_id, 2);
	memcpy(pkt + 5, &tlv_len, 2);
	if (tlv_len > 0 && tlvs != NULL) {
		memcpy(pkt + 7, tlvs, tlv_len);
	}
	(void)wlan_qrtr_send(QRTR_TYPE_DATA, src_port, node, port, pkt, 7u + tlv_len);
}

static void
cell_qmi_send_empty(uint32_t src_port, uint32_t node, uint32_t port, uint16_t msg_id)
{
	cell_qmi_send_tlv(src_port, node, port, msg_id, NULL, 0);
}

static void
cell_wds_query_runtime(void)
{
	/* WDS_GET_RUNTIME_SETTINGS (0x002D), TLV 0x10 = req_settings bitmask */
	uint8_t tlv[7];
	uint32_t mask = 0x00002318u; /* DNS(0x10) + IP(0x100) + GW(0x200) + MTU(0x2000) */

	if (cell_st.wds_port == 0) {
		return;
	}
	tlv[0] = 0x10u;
	tlv[1] = 4u;
	tlv[2] = 0u;
	memcpy(tlv + 3, &mask, 4);
	cell_qmi_send_tlv(PORT_CELL_WDS, cell_st.wds_node, cell_st.wds_port,
	    0x002du, tlv, sizeof(tlv));
}

static void
cell_wds_start_call(void)
{
	uint8_t fam_tlv[4] = { 0x01u, 1u, 0u, 4u };  /* IPv4 = 4 */
	uint8_t start_tlv[4] = { 0x19u, 1u, 0u, 4u }; /* TLV 0x19 IP family pref = IPv4 */

	if (cell_st.wds_port == 0 || cell_st.wds_handle != 0 || cell_st.wds_starting) {
		return;
	}
	cell_st.wds_starting = TRUE;
	printf("SWEET CELL: WDS starting LTE IPv4 PDP context on %u:%x\n",
	    cell_st.wds_node, cell_st.wds_port);
	cell_qmi_send_tlv(PORT_CELL_WDS, cell_st.wds_node, cell_st.wds_port,
	    0x004du, fam_tlv, sizeof(fam_tlv));
	cell_qmi_send_tlv(PORT_CELL_WDS, cell_st.wds_node, cell_st.wds_port,
	    0x0020u, start_tlv, sizeof(start_tlv));
}

static const uint8_t *
cell_tlv_find(const uint8_t *d, uint32_t len, uint8_t want_type, uint16_t *out_len)
{
	uint32_t off = 7;

	while (off + 3 <= len) {
		uint8_t t = d[off];
		uint16_t l;
		memcpy(&l, d + off + 1, 2);
		off += 3;
		if (off + l > len) {
			break;
		}
		if (t == want_type) {
			*out_len = l;
			return d + off;
		}
		off += l;
	}
	return NULL;
}

static void
cell_copy_str(char *dst, size_t dst_sz, const uint8_t *src, uint16_t src_len)
{
	size_t n = src_len < (dst_sz - 1) ? src_len : (dst_sz - 1);
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void
cell_qmi_rx(uint32_t dst_port, const uint8_t *d, uint32_t len)
{
	uint16_t msg_id, tlen = 0;
	const uint8_t *v;

	if (len < 7) {
		return;
	}
	memcpy(&msg_id, d + 3, 2);

	if (dst_port == PORT_CELL_DMS) {
		if (msg_id == 0x0021u && (v = cell_tlv_find(d, len, 0x01u, &tlen)) != NULL) {
			cell_copy_str(cell_st.mfr, sizeof(cell_st.mfr), v, tlen);
			printf("SWEET CELL: DMS mfr=%s\n", cell_st.mfr);
		} else if (msg_id == 0x0022u && (v = cell_tlv_find(d, len, 0x01u, &tlen)) != NULL) {
			cell_copy_str(cell_st.model, sizeof(cell_st.model), v, tlen);
			printf("SWEET CELL: DMS model=%s\n", cell_st.model);
		} else if (msg_id == 0x0025u && (v = cell_tlv_find(d, len, 0x11u, &tlen)) != NULL) {
			cell_copy_str(cell_st.imei, sizeof(cell_st.imei), v, tlen);
			printf("SWEET CELL: DMS imei=%s\n", cell_st.imei);
		}
	} else if (dst_port == PORT_CELL_UIM) {
		if (msg_id == 0x002fu && (v = cell_tlv_find(d, len, 0x10u, &tlen)) != NULL && tlen >= 9) {
			/* TLV 0x10: u16 gw_pri, u16 1x_pri, u16 gw_sec, u16 1x_sec, u8 num_cards, card[0].state */
			uint8_t ncards = v[8];
			cell_st.sim_state = (ncards > 0 && tlen >= 10) ? v[9] : 0;
			printf("SWEET CELL: UIM cards=%u slot0_state=%u (1=present)\n",
			    ncards, cell_st.sim_state);
		}
	} else if (dst_port == PORT_CELL_NAS) {
		if (msg_id == 0x0024u) {
			if ((v = cell_tlv_find(d, len, 0x01u, &tlen)) != NULL && tlen >= 1) {
				cell_st.reg_state = v[0];
			}
			if ((v = cell_tlv_find(d, len, 0x12u, &tlen)) != NULL && tlen >= 5) {
				memcpy(&cell_st.mcc, v, 2);
				memcpy(&cell_st.mnc, v + 2, 2);
				uint8_t dlen = v[4];
				if ((uint16_t)(5 + dlen) <= tlen) {
					cell_copy_str(cell_st.carrier, sizeof(cell_st.carrier), v + 5, dlen);
				}
			}
			printf("SWEET CELL: NAS reg=%u plmn=%u-%u carrier=%s\n",
			    cell_st.reg_state, cell_st.mcc, cell_st.mnc,
			    cell_st.carrier[0] ? cell_st.carrier : "(none)");
		} else if (msg_id == 0x0020u && (v = cell_tlv_find(d, len, 0x01u, &tlen)) != NULL && tlen >= 1) {
			cell_st.rssi_dbm = (int8_t)v[0];
			printf("SWEET CELL: NAS rssi=%d dBm\n", (int)cell_st.rssi_dbm);
		}
	} else if (dst_port == PORT_CELL_WDS) {
		if (msg_id == 0x0020u) {
			uint16_t res = 0, err_code = 0;
			cell_st.wds_starting = FALSE;
			if ((v = cell_tlv_find(d, len, 0x02u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&res, v, 2);
				memcpy(&err_code, v + 2, 2);
			}
			if (res == 0 && (v = cell_tlv_find(d, len, 0x01u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.wds_handle, v, 4);
				printf("SWEET CELL: *** WDS LTE data call UP handle=0x%08x ***\n",
				    cell_st.wds_handle);
				cell_wds_query_runtime();
			} else {
				printf("SWEET CELL: WDS start_net_if res=%u err=0x%04x\n", res, err_code);
			}
		} else if (msg_id == 0x002du) {
			if ((v = cell_tlv_find(d, len, 0x1eu, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.ipv4_addr, v, 4);
			}
			if ((v = cell_tlv_find(d, len, 0x20u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.ipv4_gw, v, 4);
			}
			if ((v = cell_tlv_find(d, len, 0x21u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.ipv4_mask, v, 4);
			}
			if ((v = cell_tlv_find(d, len, 0x15u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.ipv4_dns1, v, 4);
			}
			if ((v = cell_tlv_find(d, len, 0x16u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.ipv4_dns2, v, 4);
			}
			if ((v = cell_tlv_find(d, len, 0x29u, &tlen)) != NULL && tlen >= 4) {
				memcpy(&cell_st.pdp_mtu, v, 4);
				if (cell_st.pdp_ifp != NULL && cell_st.pdp_mtu >= 576 && cell_st.pdp_mtu <= 1500) {
					(void)ifnet_set_mtu(cell_st.pdp_ifp, cell_st.pdp_mtu);
				}
			}
			printf("SWEET CELL: *** WDS IPv4 %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u mtu %u ***\n",
			    (cell_st.ipv4_addr >> 24) & 0xffu, (cell_st.ipv4_addr >> 16) & 0xffu,
			    (cell_st.ipv4_addr >> 8) & 0xffu, cell_st.ipv4_addr & 0xffu,
			    (cell_st.ipv4_gw >> 24) & 0xffu, (cell_st.ipv4_gw >> 16) & 0xffu,
			    (cell_st.ipv4_gw >> 8) & 0xffu, cell_st.ipv4_gw & 0xffu,
			    (cell_st.ipv4_dns1 >> 24) & 0xffu, (cell_st.ipv4_dns1 >> 16) & 0xffu,
			    (cell_st.ipv4_dns1 >> 8) & 0xffu, cell_st.ipv4_dns1 & 0xffu,
			    cell_st.pdp_mtu);
		}
	} else if (dst_port == PORT_CELL_IPA) {
		cell_st.ipa_ready = TRUE;
		printf("SWEET CELL: IPA QMI rsp msg=0x%04x len=%u\n", msg_id, len);
	}
}

static errno_t
cell_pdp_output(ifnet_t ifp __unused, mbuf_t m)
{
	mbuf_freem(m);
	return 0;
}

static errno_t
cell_pdp_ioctl(ifnet_t ifp, unsigned long cmd, void *data __unused)
{
	if (cmd == SIOCSIFFLAGS) {
		if (ifnet_flags(ifp) & IFF_UP) {
			(void)ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
		} else {
			(void)ifnet_set_flags(ifp, 0, IFF_RUNNING);
		}
		return 0;
	}
	return 0;
}

static void
cell_pdp_attach_once(void)
{
	struct ifnet_init_params p;
	errno_t err;

	if (cell_st.pdp_attached) {
		return;
	}
	bzero(&p, sizeof(p));
	p.uniqueid = "lavender-pdp0";
	p.uniqueid_len = 13;
	p.name = "pdp_ip";
	p.unit = 0;
	p.family = IFNET_FAMILY_ETHERNET;
	p.type = IFT_CELLULAR;
	p.output = cell_pdp_output;
	p.ioctl = cell_pdp_ioctl;
	err = ifnet_allocate(&p, &cell_st.pdp_ifp);
	if (err != 0) {
		printf("SWEET CELL: pdp_ip0 allocate err=%d\n", err);
		return;
	}
	(void)ifnet_set_mtu(cell_st.pdp_ifp, 1500);
	(void)ifnet_set_flags(cell_st.pdp_ifp, IFF_UP | IFF_POINTOPOINT | IFF_MULTICAST | IFF_RUNNING, 0xffff);
	err = ifnet_attach(cell_st.pdp_ifp, NULL);
	if (err == 0) {
		cell_st.pdp_attached = TRUE;
		printf("SWEET CELL: pdp_ip0 cellular ifnet attached (IPA=%u)\n", cell_st.ipa_ready ? 1u : 0u);
	} else {
		printf("SWEET CELL: pdp_ip0 attach err=%d\n", err);
	}
}

static int
cell_cdev_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	return 0;
}

static int
cell_cdev_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	return 0;
}

static int
cell_cdev_read(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	char buf[256];
	int n;

	if (cell_st.at_reply_len > 0) {
		uint32_t take = cell_st.at_reply_len;
		if ((user_ssize_t)take > uio_resid(uio)) {
			take = (uint32_t)uio_resid(uio);
		}
		cell_st.at_reply_len = 0;
		return uiomove(cell_st.at_reply, (int)take, uio);
	}
	n = snprintf(buf, sizeof(buf),
	    "DMS=%u:%x UIM=%u:%x NAS=%u:%x WDS=%u:%x SIM=%u REG=%u PLMN=%u-%u CARRIER=%s RSSI=%d IMEI=%s\n",
	    cell_st.dms_node, cell_st.dms_port, cell_st.uim_node, cell_st.uim_port,
	    cell_st.nas_node, cell_st.nas_port, cell_st.wds_node, cell_st.wds_port,
	    cell_st.sim_state, cell_st.reg_state, cell_st.mcc, cell_st.mnc,
	    cell_st.carrier[0] ? cell_st.carrier : "NONE", (int)cell_st.rssi_dbm,
	    cell_st.imei[0] ? cell_st.imei : "UNKNOWN");
	if (n < 0) {
		return 0;
	}
	if ((user_ssize_t)n > uio_resid(uio)) {
		n = (int)uio_resid(uio);
	}
	return uiomove(buf, n, uio);
}

static int
cell_cdev_write(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	char cmd[128];
	int n = (int)uio_resid(uio);
	int err;

	if (n <= 0) {
		return 0;
	}
	if (n >= (int)sizeof(cmd)) {
		n = (int)sizeof(cmd) - 1;
	}
	err = uiomove(cmd, n, uio);
	if (err != 0) {
		return err;
	}
	cmd[n] = '\0';

	/* CommCenter AT-to-QMI translator */
	if (strncmp(cmd, "AT+CGMI", 7) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n%s\r\n\r\nOK\r\n", cell_st.mfr[0] ? cell_st.mfr : "Qualcomm");
	} else if (strncmp(cmd, "AT+CGMM", 7) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n%s\r\n\r\nOK\r\n", cell_st.model[0] ? cell_st.model : "SDM660");
	} else if (strncmp(cmd, "AT+CGSN", 7) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n%s\r\n\r\nOK\r\n", cell_st.imei[0] ? cell_st.imei : "000000000000000");
	} else if (strncmp(cmd, "AT+CPIN?", 8) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CPIN: %s\r\n\r\nOK\r\n", cell_st.sim_state == 1 ? "READY" : "SIM NOT INSERTED");
	} else if (strncmp(cmd, "AT+CSQ", 6) == 0) {
		int csq = (cell_st.rssi_dbm < -113 || cell_st.rssi_dbm >= 0) ? 99 : ((int)cell_st.rssi_dbm + 113) / 2;
		if (csq < 0) csq = 0;
		if (csq > 31 && csq != 99) csq = 31;
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CSQ: %d,99\r\n\r\nOK\r\n", csq);
	} else if (strncmp(cmd, "AT+CREG?", 8) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CREG: 0,%u\r\n\r\nOK\r\n", cell_st.reg_state == 1 ? 1u : 0u);
	} else if (strncmp(cmd, "AT+COPS?", 8) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+COPS: 0,0,\"%s\",7\r\n\r\nOK\r\n", cell_st.carrier[0] ? cell_st.carrier : "");
	} else if (strncmp(cmd, "AT+CGMR", 7) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\nMPSS.AT.4.0.c2-SDM660\r\n\r\nOK\r\n");
	} else if (strncmp(cmd, "AT+CFUN?", 8) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CFUN: 1\r\n\r\nOK\r\n");
	} else if (strncmp(cmd, "AT+CGREG?", 9) == 0 || strncmp(cmd, "AT+CEREG?", 9) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CEREG: 0,%u\r\n\r\nOK\r\n", cell_st.reg_state == 1 ? 1u : 0u);
	} else if (strncmp(cmd, "AT+CGDCONT?", 11) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CGDCONT: 1,\"IPV4V6\",\"internet\",\"%u.%u.%u.%u\",0,0\r\n\r\nOK\r\n",
		    (cell_st.ipv4_addr >> 24) & 0xffu, (cell_st.ipv4_addr >> 16) & 0xffu,
		    (cell_st.ipv4_addr >> 8) & 0xffu, cell_st.ipv4_addr & 0xffu);
	} else if (strncmp(cmd, "AT+CGPADDR", 10) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CGPADDR: 1,\"%u.%u.%u.%u\"\r\n\r\nOK\r\n",
		    (cell_st.ipv4_addr >> 24) & 0xffu, (cell_st.ipv4_addr >> 16) & 0xffu,
		    (cell_st.ipv4_addr >> 8) & 0xffu, cell_st.ipv4_addr & 0xffu);
	} else if (strncmp(cmd, "AT+CGACT?", 9) == 0) {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\n+CGACT: 1,%u\r\n\r\nOK\r\n", cell_st.wds_handle != 0 ? 1u : 0u);
	} else if (strncmp(cmd, "AT+CGACT=1", 10) == 0) {
		cell_wds_start_call();
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply),
		    "\r\nOK\r\n");
	} else if (strncmp(cmd, "AT+POLL", 7) == 0) {
		cell_qmi_send_empty(PORT_CELL_UIM, cell_st.uim_node, cell_st.uim_port, 0x002fu);
		cell_qmi_send_empty(PORT_CELL_NAS, cell_st.nas_node, cell_st.nas_port, 0x0024u);
		cell_qmi_send_empty(PORT_CELL_NAS, cell_st.nas_node, cell_st.nas_port, 0x0020u);
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply), "\r\nOK\r\n");
	} else {
		cell_st.at_reply_len = (uint32_t)snprintf(cell_st.at_reply, sizeof(cell_st.at_reply), "\r\nOK\r\n");
	}
	return 0;
}

static struct cdevsw cell_cdevsw = {
	.d_open     = cell_cdev_open,
	.d_close    = cell_cdev_close,
	.d_read     = cell_cdev_read,
	.d_write    = cell_cdev_write,
	.d_ioctl    = eno_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_ttys     = NULL,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type     = D_TTY,
};

static void
cell_cdev_init_once(void)
{
	int maj;
	if (cell_st.cdev_ready) {
		return;
	}
	maj = cdevsw_add(-1, &cell_cdevsw);
	if (maj >= 0) {
		(void)devfs_make_node(makedev(maj, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
		    0666, "lavender-cell");
		(void)devfs_make_node(makedev(maj, 1), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
		    0666, "dlci.spi-baseband.0");
		(void)devfs_make_node(makedev(maj, 2), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
		    0666, "dlci.spi-baseband.extra_0");
		cell_st.cdev_ready = TRUE;
		printf("SWEET CELL: /dev/lavender-cell + /dev/dlci.spi-baseband.{0,extra_0} ready (major %d)\n", maj);
	}
}

static void
cell_on_new_server(uint32_t svc, uint32_t node, uint32_t port)
{
	cell_cdev_init_once();
	if (svc == QMI_SVC_DMS && cell_st.dms_port == 0) {
		cell_st.dms_node = node;
		cell_st.dms_port = port;
		printf("SWEET CELL: *** DMS 0x02 up at %u:%x — querying mfr/model/IMEI ***\n", node, port);
		cell_qmi_send_empty(PORT_CELL_DMS, node, port, 0x0021u);
		cell_qmi_send_empty(PORT_CELL_DMS, node, port, 0x0022u);
		cell_qmi_send_empty(PORT_CELL_DMS, node, port, 0x0025u);
	} else if (svc == QMI_SVC_UIM && cell_st.uim_port == 0) {
		cell_st.uim_node = node;
		cell_st.uim_port = port;
		printf("SWEET CELL: *** UIM 0x0b up at %u:%x — querying SIM card status ***\n", node, port);
		cell_qmi_send_empty(PORT_CELL_UIM, node, port, 0x002fu);
	} else if (svc == QMI_SVC_NAS && cell_st.nas_port == 0) {
		cell_st.nas_node = node;
		cell_st.nas_port = port;
		printf("SWEET CELL: *** NAS 0x03 up at %u:%x — querying serving system + RSSI ***\n", node, port);
		cell_qmi_send_empty(PORT_CELL_NAS, node, port, 0x0024u);
		cell_qmi_send_empty(PORT_CELL_NAS, node, port, 0x0020u);
	} else if (svc == QMI_SVC_WDS && cell_st.wds_port == 0) {
		cell_st.wds_node = node;
		cell_st.wds_port = port;
		printf("SWEET CELL: *** WDS 0x01 up at %u:%x (LTE data ready) ***\n", node, port);
		cell_pdp_attach_once();
	} else if (svc == QMI_SVC_IPA && cell_st.ipa_port == 0) {
		cell_st.ipa_node = node;
		cell_st.ipa_port = port;
		printf("SWEET CELL: *** IPA 0x31 up at %u:%x — sending IPA_IND_REG (skipping empty INIT_MODEM) ***\n", node, port);
		/*
		 * 0753: Only send IPA_IND_REG (0x0020). Sending an empty INIT_MODEM
		 * (0x0021) without platform_type=MSM_ARCH(2) and IPA SRAM tables
		 * triggers MPSS SSR "IPA Assert: Invalid Platform Type 0", killing
		 * WLFW (Wi-Fi) and all cellular QMI services before bring-up.
		 */
		cell_qmi_send_empty(PORT_CELL_IPA, node, port, 0x0020u);
	}
}

static boolean_t
wlan_svc_rx(uint32_t src_node, uint32_t src_port, uint32_t dst_port,
    const uint8_t *d, uint32_t len)
{
	uint16_t txn, msg;

	if (dst_port == PORT_RMTFS) {
		wlan_rmtfs_rx(src_node, src_port, d, len);
		return TRUE;
	}
	if (dst_port == PORT_WLFW) {
		wlfw_rx(src_node, src_port, d, len);
		return TRUE;
	}
	if (dst_port >= PORT_CELL_DMS && dst_port <= PORT_CELL_IPA) {
		cell_qmi_rx(dst_port, d, len);
		return TRUE;
	}
	if (dst_port == PORT_TFTP) {
		wlan_tftp_req(src_node, src_port, d, len);
		return TRUE;
	}
	if (dst_port >= PORT_SESS_BASE &&
	    dst_port < PORT_SESS_BASE + TFTP_MAX_SESS) {
		wlan_tftp_sess_rx(dst_port, src_port, d, len);
		return TRUE;
	}
	if (dst_port != PORT_PDM || len < 7 || d[0] != QMI_REQ) {
		return FALSE;
	}
	memcpy(&txn, d + 1, 2);
	memcpy(&msg, d + 3, 2);
	wlan_pdm_rx(src_node, src_port, txn, msg, d, len);
	return TRUE;
}

static void
wlan_qrtr_rx(const uint8_t *p, uint32_t len)
{
	uint32_t type, src_node, src_port, dst_node, dst_port, size, hlen, confirm;
	const struct qrtr_ctrl *c;

	if (len >= sizeof(struct qrtr_hdr_v1) && p[0] == 1 && p[1] == 0 &&
	    p[2] == 0 && p[3] == 0) {
		const struct qrtr_hdr_v1 *h =
		    (const struct qrtr_hdr_v1 *)(const void *)p;

		type = h->type;
		src_node = h->src_node;
		src_port = h->src_port;
		dst_node = h->dst_node;
		dst_port = h->dst_port;
		size = h->size;
		hlen = sizeof(*h);
		confirm = h->confirm_rx;
		q_ver = 1;
	} else if (len >= sizeof(struct qrtr_hdr_v2) && p[0] == 2) {
		const struct qrtr_hdr_v2 *h =
		    (const struct qrtr_hdr_v2 *)(const void *)p;

		type = h->type;
		src_node = h->src_node;
		src_port = h->src_port == 0xfffe ? QRTR_PORT_CTRL : h->src_port;
		dst_node = h->dst_node;
		dst_port = h->dst_port == 0xfffe ? QRTR_PORT_CTRL : h->dst_port;
		size = h->size;
		hlen = sizeof(*h) + h->optlen * 4;
		confirm = h->flags & 1;
		q_ver = 2;
	} else {
		printf("SWEET WLAN: qrtr bad packet, %u bytes\n", len);
		return;
	}
	if (hlen + size > len) {
		return;
	}
	c = (const struct qrtr_ctrl *)(const void *)(p + hlen);

	switch (type) {
	case QRTR_TYPE_HELLO:
		q_modem_node = src_node;
		q_hello_rx = TRUE;
		q_hello_sent = FALSE;
		printf("SWEET WLAN: qrtr v%u HELLO from node %u\n", q_ver,
		    src_node);
		break;
	case QRTR_TYPE_NEW_LOOKUP:
		printf("SWEET WLAN: qrtr lookup from node %u, re-announcing\n",
		    src_node);
		wlan_svc_announce();
		break;
	case QRTR_TYPE_NEW_SERVER:
		if (size < sizeof(*c)) {
			break;
		}
		printf("SWEET WLAN: service %x:%x node %u port %x %s\n",
		    c->a, c->b, c->c, c->d, wlan_svc_name(c->a));
		if (c->a == QMI_SVC_WLFW) {
			printf("SWEET WLAN: *** WLFW 0x45 up: node %u port "
			    "%x ***\n", c->c, c->d);
			q_wlfw_seen = TRUE;
			wlfw_start(c->c, c->d);
		} else if (c->a == QMI_SVC_DMS || c->a == QMI_SVC_UIM ||
		    c->a == QMI_SVC_NAS || c->a == QMI_SVC_WDS || c->a == QMI_SVC_IPA) {
			cell_on_new_server(c->a, c->c, c->d);
		}
		break;
	case QRTR_TYPE_DATA:
		if (confirm) {
			struct qrtr_ctrl r = { QRTR_TYPE_RESUME_TX,
				dst_node, dst_port, 0, 0 };

			/* Never dropped: the peer blocks after 10 misses. */
			(void)wlan_qrtr_send_ctl(QRTR_TYPE_RESUME_TX,
			    dst_port, src_node, src_port, &r, sizeof(r));
		}
		(void)wlan_svc_rx(src_node, src_port, dst_port, p + hlen,
		    size);
		break;
	case QRTR_TYPE_RESUME_TX:
		/*
		 * The modem confirms our DATA with RESUME_TX; for the TFTP
		 * session ports that proves it consumed the packet.
		 */
		if (dst_port >= PORT_SESS_BASE &&
		    dst_port < PORT_SESS_BASE + TFTP_MAX_SESS) {
			printf("SWEET WLAN: qrtr RESUME_TX node %u port %x "
			    "to %x\n", src_node, src_port, dst_port);
		}
		break;
	default:
		printf("SWEET WLAN: qrtr type %u node %u port %x to %x "
		    "size %u\n", type, src_node, src_port, dst_port, size);
		break;
	}
}

static boolean_t
wlan_rx_one(void)
{
	struct glink_msg m;
	uint32_t avail = wlan_rx_avail(), n;

	if (avail < sizeof(m)) {
		return FALSE;
	}
	wlan_rx_peek(0, &m, sizeof(m));
	g_rx_msgs++;
	switch (m.cmd) {
	case CMD_VERSION:
		wlan_rx_advance(8);
		printf("SWEET WLAN: glink VERSION %u features %x\n", m.p1,
		    m.p2);
		if (m.p1 != 0) {
			g_features &= m.p2;
			wlan_glink_cmd(CMD_VERSION_ACK, 1, g_features);
		}
		break;
	case CMD_VERSION_ACK:
		wlan_rx_advance(8);
		printf("SWEET WLAN: glink VERSION_ACK %u features %x\n", m.p1,
		    m.p2);
		if (m.p1 != 0 && m.p2 != g_features) {
			g_features &= m.p2;
			wlan_glink_cmd(CMD_VERSION, 1, g_features);
		}
		break;
	case CMD_OPEN: {
		char name[33] = {};

		n = (8 + m.p2 + 7) & ~7u;
		if (avail < n) {
			return FALSE;
		}
		wlan_rx_peek(8, name, MIN(m.p2, 32u));
		wlan_rx_advance(n);
		printf("SWEET WLAN: glink modem OPEN \"%s\" rcid %u\n", name,
		    m.p1);
		if (wlan_name_eq(name, GLINK_CHAN_NAME)) {
			g_rcid = m.p1;
			g_remote_open = TRUE;
			wlan_glink_cmd(CMD_OPEN_ACK, (uint16_t)g_rcid, 0);
			if (!g_open_sent) {
				wlan_glink_open();
			}
		} else {
			/* 0749/0754: ACK secondary MPSS channels and track DIAG_CNTL/DIAG rcids */
			if (wlan_name_eq(name, "DIAG_CNTL")) {
				g_diag_cntl_rcid = m.p1;
			} else if (wlan_name_eq(name, "DIAG")) {
				g_diag_rcid = m.p1;
			} else if (wlan_name_eq(name, "DIAG_CMD")) {
				g_diag_cmd_rcid = m.p1;
			}
			wlan_glink_cmd(CMD_OPEN_ACK, m.p1, 0);
		}
		break;
	}
	case CMD_OPEN_ACK:
		wlan_rx_advance(8);
		printf("SWEET WLAN: glink OPEN_ACK lcid %u\n", m.p1);
		if (m.p1 == GLINK_LCID) {
			g_open_acked = TRUE;
		} else if (m.p1 == GLINK_LCID_DIAG_CNTL || m.p1 == GLINK_LCID_DIAG ||
		    m.p1 == GLINK_LCID_DIAG_CMD) {
			wlan_glink_intents_ch(m.p1, 4, GLINK_INTENT_SIZE);
		}
		break;
	case CMD_CLOSE:
		wlan_rx_advance(8);
		printf("SWEET WLAN: glink modem CLOSE rcid %u\n", m.p1);
		wlan_glink_cmd(CMD_CLOSE_ACK, m.p1, 0);
		if (m.p1 == g_rcid) {
			g_remote_open = FALSE;
		}
		break;
	case CMD_INTENT:
		n = (8 + 8 * m.p2 + 7) & ~7u;
		if (avail < n) {
			return FALSE;
		}
		for (uint32_t i = 0; i < m.p2; i++) {
			uint32_t pair[2];
			unsigned k;

			wlan_rx_peek(8 + 8 * i, pair, 8);
			if (m.p1 != g_rcid) {
				if (g_diag_cntl_rcid != 0 && m.p1 == g_diag_cntl_rcid && pair[0] >= 16u) {
					g_diag_cntl_ri_id = pair[1];
					g_diag_cntl_ri_valid = TRUE;
				}
				continue;
			}
			/*
			 * The modem re-announces an id when it reuses a
			 * buffer; update that slot instead of appending a
			 * duplicate, or the table fills with stale ids.
			 */
			for (k = 0; k < g_ri_count; k++) {
				if (g_ri[k].id == pair[1]) {
					g_ri[k].size = pair[0];
					g_ri[k].used = FALSE;
					break;
				}
			}
			if (k == g_ri_count && g_ri_count < GLINK_MAX_INTENTS) {
				g_ri[g_ri_count].size = pair[0];
				g_ri[g_ri_count].id = pair[1];
				g_ri[g_ri_count].used = FALSE;
				g_ri_count++;
			}
			if (pair[0] != g_last_intent_size) {
				g_last_intent_size = pair[0];
				printf("SWEET WLAN: glink intent %x bytes id %x\n",
				    pair[0], pair[1]);
			}
			if (pair[0] > g_max_intent_size) {
				g_max_intent_size = pair[0];
			}
		}
		wlan_rx_advance(n);
		g_intent_req_sent = FALSE;
		break;
	case CMD_RX_DONE:
	case CMD_RX_DONE_W_REUSE:
		wlan_rx_advance(8);
		for (unsigned i = 0; i < g_ri_count; i++) {
			if (g_ri[i].id == m.p2) {
				if (m.cmd == CMD_RX_DONE_W_REUSE) {
					g_ri[i].used = FALSE;
				} else {
					g_ri[i] = g_ri[--g_ri_count];
				}
				break;
			}
		}
		break;
	case CMD_RX_INTENT_REQ:
		wlan_rx_advance(8);
		if (m.p1 == g_rcid) {
			wlan_glink_intents(1, MAX(m.p2, GLINK_INTENT_SIZE));
			wlan_glink_cmd(CMD_RX_INTENT_REQ_ACK, GLINK_LCID, 1);
		} else if (g_diag_cntl_rcid != 0 && m.p1 == g_diag_cntl_rcid) {
			wlan_glink_intents_ch(GLINK_LCID_DIAG_CNTL, 1, MAX(m.p2, GLINK_INTENT_SIZE));
			wlan_glink_cmd(CMD_RX_INTENT_REQ_ACK, GLINK_LCID_DIAG_CNTL, 1);
		} else if (g_diag_rcid != 0 && m.p1 == g_diag_rcid) {
			wlan_glink_intents_ch(GLINK_LCID_DIAG, 1, MAX(m.p2, GLINK_INTENT_SIZE));
			wlan_glink_cmd(CMD_RX_INTENT_REQ_ACK, GLINK_LCID_DIAG, 1);
		} else if (g_diag_cmd_rcid != 0 && m.p1 == g_diag_cmd_rcid) {
			wlan_glink_intents_ch(GLINK_LCID_DIAG_CMD, 1, MAX(m.p2, GLINK_INTENT_SIZE));
			wlan_glink_cmd(CMD_RX_INTENT_REQ_ACK, GLINK_LCID_DIAG_CMD, 1);
		} else {
			/* 0750: reject intent req on unowned secondary channels cleanly */
			wlan_glink_cmd(CMD_RX_INTENT_REQ_ACK, m.p1, 0);
		}
		break;
	case CMD_RX_INTENT_REQ_ACK:
		wlan_rx_advance(8);
		if (m.p2 == 0) {
			g_intent_req_sent = FALSE;
		}
		break;
	case CMD_CLOSE_ACK:
	case CMD_SIGNALS:
		wlan_rx_advance(8);
		break;
	case CMD_READ_NOTIF:
		wlan_rx_advance(8);
		if (apcs != 0) {
			*(volatile uint32_t *)(apcs + APCS_IPC_OFF) =
			    1u << GLINK_IRQ_BIT;
		}
		wlan_mb();
		break;
	case CMD_TX_DATA:
	case CMD_TX_DATA_CONT: {
		uint32_t hdr[2];

		if (avail < 16) {
			return FALSE;
		}
		wlan_rx_peek(8, hdr, 8);
		n = (16 + hdr[0] + 7) & ~7u;
		if (avail < n) {
			return FALSE;
		}
		if (m.cmd == CMD_TX_DATA) {
			g_asm_len = 0;
		}
		if (g_asm_len + hdr[0] <= sizeof(g_asm)) {
			wlan_rx_peek(16, g_asm + g_asm_len, hdr[0]);
			g_asm_len += hdr[0];
		}
		wlan_rx_advance(n);
		if (hdr[1] == 0) {
			uint16_t rx_lcid = GLINK_LCID;
			if (m.p1 == g_rcid) {
				wlan_qrtr_rx(g_asm, g_asm_len);
			} else if (g_diag_cntl_rcid != 0 && m.p1 == g_diag_cntl_rcid) {
				rx_lcid = GLINK_LCID_DIAG_CNTL;
				if (g_asm_len >= 8u && g_asm[0] == 11u && g_asm[1] == 0u && g_asm[2] == 0u && g_asm[3] == 0u) {
					wlan_diag_send_feature();
				}
			} else if (g_diag_rcid != 0 && m.p1 == g_diag_rcid) {
				rx_lcid = GLINK_LCID_DIAG;
			} else if (g_diag_cmd_rcid != 0 && m.p1 == g_diag_cmd_rcid) {
				rx_lcid = GLINK_LCID_DIAG_CMD;
			}
			if (g_features & 1) {
				wlan_glink_cmd(CMD_RX_DONE_W_REUSE,
				    rx_lcid, m.p2);
			} else {
				wlan_glink_cmd(CMD_RX_DONE, rx_lcid, m.p2);
				wlan_glink_intents_ch(rx_lcid, 1, GLINK_INTENT_SIZE);
			}
		}
		break;
	}
	default:
		printf("SWEET WLAN: glink unknown cmd %u (%x %x)\n", m.cmd,
		    m.p1, m.p2);
		g_rx = NULL;
		return FALSE;
	}
	return TRUE;
}

static uint8_t *
wlan_glink_rx_fifo(struct smem_part_hdr *part, uint32_t *sz)
{
	uint8_t *v = (uint8_t *)wlan_f2_item_cached(part, ITEM_GLINK_RX, sz);

	if (v != NULL) {
		return v;
	}
	return (uint8_t *)wlan_f2_item(part, ITEM_GLINK_RX, sz);
}

static void
cell_poll(unsigned ms)
{
	if (ms - cell_st.last_poll_ms < 5000u) {
		return;
	}
	cell_st.last_poll_ms = ms;
	if (cell_st.uim_port != 0 && cell_st.sim_state != 1) {
		cell_qmi_send_empty(PORT_CELL_UIM, cell_st.uim_node, cell_st.uim_port, 0x002fu);
	}
	if (cell_st.nas_port != 0 && cell_st.reg_state != 1) {
		cell_qmi_send_empty(PORT_CELL_NAS, cell_st.nas_node, cell_st.nas_port, 0x0024u);
		cell_qmi_send_empty(PORT_CELL_NAS, cell_st.nas_node, cell_st.nas_port, 0x0020u);
	}
	if (cell_st.reg_state == 1 && cell_st.wds_port != 0 &&
	    cell_st.wds_handle == 0 && !cell_st.wds_starting) {
		cell_wds_start_call();
	}
}

static void
wlan_glink_poll(unsigned ms)
{
	g_ms = ms;
	wlan_tftp_tick(ms);
	wlan_glink_ctl_flush();
	cell_poll(ms);
	if (g_desc != NULL) {
		uint32_t d0 = g_desc[0], d1 = g_desc[1], d2 = g_desc[2];
		uint32_t d3 = g_desc[3];

		if (d0 != g_last_desc[0] || d1 != g_last_desc[1] ||
		    d2 != g_last_desc[2] || d3 != g_last_desc[3]) {
			static uint32_t desc_log_cnt;
			g_last_desc[0] = d0;
			g_last_desc[1] = d1;
			g_last_desc[2] = d2;
			g_last_desc[3] = d3;
			if (!wlan_tftp_active() || (desc_log_cnt & 0xffu) == 0) {
				printf("SWEET WLAN: t=%u desc tx %x/%x rx %x/%x\n",
				    ms, d0, d1, d2, d3);
			}
			desc_log_cnt++;
		}
	}
	/* Re-ring while the remote has not answered: it may have missed the
	 * first doorbell if its transport was still initializing. */
	if (!g_remote_open && g_tx != NULL && ms != 0 && (ms % 500) == 0 &&
	    apcs != 0) {
		*(volatile uint32_t *)(apcs + APCS_IPC_OFF) =
		    1u << GLINK_IRQ_BIT;
		wlan_mb();
	}
	if (g_rx == NULL && g_part != NULL) {
		uint32_t sz = 0;

		g_rx = wlan_glink_rx_fifo(g_part, &sz);
		if (g_rx != NULL) {
			g_rx_len = sz;
			printf("SWEET WLAN: glink modem RX FIFO %u bytes\n",
			    sz);
		}
	}
	for (int i = 0; i < 64 && g_rx != NULL && wlan_rx_one(); i++) {
	}
	/* A RESUME_TX generated while handling RX should leave right away. */
	wlan_glink_ctl_flush();
	if (q_pending_len != 0) {
		unsigned i;

		for (i = 0; i < g_ri_count; i++) {
			if (!g_ri[i].used && g_ri[i].size >= q_pending_len) {
				break;
			}
		}
		if (i < g_ri_count) {
			struct glink_data_hdr h = { { CMD_TX_DATA,
			    GLINK_LCID, g_ri[i].id }, q_pending_len, 0 };

			g_ri[i].used = TRUE;
			if (wlan_tx_write(&h, sizeof(h), q_pending,
			    q_pending_len)) {
				q_pending_len = 0;
			} else {
				g_ri[i].used = FALSE;
			}
		} else if (!g_intent_req_sent) {
			wlan_glink_cmd(CMD_RX_INTENT_REQ, GLINK_LCID,
			    q_pending_len);
			g_intent_req_sent = TRUE;
		}
	}
	if (wlan_chan_up() && !g_intents_sent) {
		wlan_glink_intents(GLINK_OUR_INTENTS, GLINK_INTENT_SIZE);
		g_intents_sent = TRUE;
		printf("SWEET WLAN: t=%u ms IPCRTR open, %u intents sent\n", ms,
		    GLINK_OUR_INTENTS);
	}
	if (wlan_chan_up() && !q_hello_sent) {
		struct qrtr_ctrl c = { QRTR_TYPE_HELLO, 0, 0, 0, 0 };

		wlan_qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, q_modem_node,
		    QRTR_PORT_CTRL, &c, sizeof(c));
		q_hello_sent = TRUE;
		printf("SWEET WLAN: t=%u ms sent qrtr HELLO to node %x\n", ms,
		    q_modem_node);
	}
	if (wlan_chan_up() && q_hello_rx && !q_announced) {
		wlan_svc_announce();
		q_announced = TRUE;
	}
	if (ms >= 2000 && !g_open_sent && g_rx != NULL) {
		printf("SWEET WLAN: t=%u ms modem did not open IPCRTR, "
		    "opening it\n", ms);
		wlan_glink_open();
	}
}

static boolean_t
wlan_glink_start(struct smem_part_hdr *part)
{
	uint32_t *desc;
	uint32_t sz = 0;

	g_part = part;
	desc = (uint32_t *)wlan_smem_alloc(part, ITEM_GLINK_DESC, 32);
	if (desc == NULL) {
		printf("SWEET WLAN: glink descriptor allocation failed\n");
		return FALSE;
	}
	g_desc = desc;
	g_tx = (uint8_t *)wlan_smem_alloc(part, ITEM_GLINK_TX, GLINK_TX_SIZE);
	if (g_tx == NULL) {
		printf("SWEET WLAN: glink TX FIFO allocation failed\n");
		return FALSE;
	}
	g_rx = wlan_glink_rx_fifo(part, &sz);
	if (g_rx != NULL) {
		g_rx_len = sz;
	}
	printf("SWEET WLAN: glink desc before %08x %08x %08x %08x\n", desc[0],
	    desc[1], desc[2], desc[3]);
	desc[1] = 0;                            /* tx head */
	desc[2] = 0;                            /* rx tail */
	wlan_mb();
	printf("SWEET WLAN: glink up: tx %08x, rx %s (%u bytes)\n",
	    (uint32_t)(vm_offset_t)g_tx, g_rx != NULL ? "ready" : "wait", sz);
	wlan_glink_cmd(CMD_VERSION, 1, g_features);
	return TRUE;
}

/* --- F2 step 5c: RPM GLINK and the WCN3990 rails ------------------------ */
/*
 * The four icnss supplies are RPM-SMD resources driven through the RPM's
 * own GLINK edge: a 28 KiB msgram at 0x778000 with a TOC in its last 256
 * bytes, two FIFOs ("ap2r" TX, "r2ap" RX) and IPC bit 0 in the APCS
 * register. Bergamota votes these rails at the start of its WLAN stage;
 * without them the modem's loader fills its buffer and blocks when it
 * starts writing the firmware to the (dead) WCN3990 (0747/0750 stall at
 * ~380 KB).
 */
#define RPM_MSGRAM_PA     0x778000u
#define RPM_MSGRAM_SIZE   0x7000u
#define RPM_TOC_OFF       (RPM_MSGRAM_SIZE - 256u)
#define RPM_TOC_MAGIC     0x67727430u   /* "grt0" */
#define RPM_FIFO_AP2R     0x61703272u   /* "ap2r" */
#define RPM_FIFO_R2AP     0x72326170u   /* "r2ap" */
#define RPM_IPC_BIT       0u
#define RPM_LCID          1u
#define RPM_CHAN          "rpm_requests"
#define RPM_RSC_LDOA      0x616f646cu   /* "ldoa" */
#define RPM_RSC_CLK_BUF_A 0x616b6c63u   /* "clka" */
#define RPM_RSC_AGGR_CLK  0x72676761u   /* "aggr" (QCOM_SMD_RPM_AGGR_CLK) */
#define RPM_KEY_PCCB      0x62636370u   /* "pccb" pin-ctrl clk buffer */
#define RPM_KEY_KHZ       0x007a484bu   /* "KHz" (QCOM_RPM_SMD_KEY_RATE) */
#define GICD_PA           0x17a00000u
#define GICD_SIZE         0x10000u
#define GICD_ICENABLER6   0x198u        /* disable SPI 168 from trapping sleh_irq */
#define GICD_ISPENDR6     0x218u        /* GIC IDs 192..223 */
#define GICD_ICPENDR6     0x298u
#define GICD_ICFGR12      0xc30u        /* IDs 192..207, 2 bits each */
#define RPM_GIC_BIT       0x100u        /* SPI 168 -> ID 200 -> bit 8 */
#define RPM_KEY_SWEN      0x6e657773u   /* "swen" */
#define RPM_KEY_PCEN      0x6e656370u   /* "pcen" */
#define RPM_KEY_PCMD      0x646d6370u   /* "pcmd" */
#define RPM_KEY_UV        0x7675u       /* "uv" */
#define RPM_SET_ACTIVE    0u
#define RPM_SET_SLEEP     1u

static vm_offset_t rpm_va;
static uint32_t rpm_tx_off, rpm_tx_len, rpm_rx_off, rpm_rx_len;
static uint32_t rpm_msg_id;
static uint32_t rpm_ack_cnt;
static boolean_t rpm_open, rpm_ver, rpm_remote_open;
static boolean_t rpm_rails_done;
static boolean_t rpm_kick = TRUE;

static uint32_t
rpm_rd32(uint32_t off)
{
	return *(volatile uint32_t *)(rpm_va + off);
}

static void
rpm_wr32(uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(rpm_va + off) = val;
	wlan_mb();
}

static uint32_t
rpm_tx_avail(void)
{
	uint32_t head = rpm_rd32(rpm_tx_off + 4);
	uint32_t tail = rpm_rd32(rpm_tx_off);

	return tail <= head ? rpm_tx_len - head + tail : tail - head;
}

/* Write one GLINK message into the RPM TX FIFO with strict 32-bit MSGRAM stores. */
static boolean_t
rpm_tx(const uint8_t *hdr, uint32_t hlen, const uint8_t *data, uint32_t dlen)
{
	uint8_t pkt[256];
	uint32_t total = hlen + dlen;
	uint32_t pad = (total + 7u) & ~7u;
	uint32_t head;
	unsigned n;

	if (pad > sizeof(pkt) || (rpm_tx_len & 3u) != 0) {
		return FALSE;
	}
	memset(pkt, 0, pad);
	memcpy(pkt, hdr, hlen);
	if (dlen != 0) {
		memcpy(pkt + hlen, data, dlen);
	}
	head = rpm_rd32(rpm_tx_off + 4) & ~3u;
	if (rpm_tx_avail() < pad + 4u) {
		for (n = 0; n < 100 && rpm_tx_avail() < pad + 4u; n++) {
			wlan_wait(1);
		}
		head = rpm_rd32(rpm_tx_off + 4) & ~3u;
		if (rpm_tx_avail() < pad + 4u) {
			printf("SWEET RPM: TX FIFO full (%u need, %u free)\n",
			    pad, rpm_tx_avail());
			return FALSE;
		}
	}
	for (uint32_t i = 0; i < pad; i += 4) {
		uint32_t w;

		memcpy(&w, pkt + i, 4);
		rpm_wr32(rpm_tx_off + 8 + head, w);
		head += 4;
		if (head >= rpm_tx_len) {
			head = 0;
		}
	}
	rpm_wr32(rpm_tx_off + 4, head);
	if (apcs != 0 && rpm_kick) {
		*(volatile uint32_t *)(apcs + APCS_IPC_OFF) = 1u << RPM_IPC_BIT;
		wlan_mb();
	}
	return TRUE;
}

static void
rpm_cmd(uint16_t cmd, uint16_t p1, uint32_t p2)
{
	uint8_t h[8];

	h[0] = (uint8_t)cmd;
	h[1] = (uint8_t)(cmd >> 8);
	h[2] = (uint8_t)p1;
	h[3] = (uint8_t)(p1 >> 8);
	h[4] = (uint8_t)p2;
	h[5] = (uint8_t)(p2 >> 8);
	h[6] = (uint8_t)(p2 >> 16);
	h[7] = (uint8_t)(p2 >> 24);
	(void)rpm_tx(h, sizeof(h), NULL, 0);
}

static void
rpm_data(const uint8_t *data, uint32_t len)
{
	uint8_t h[16];

	h[0] = 9;                   /* CMD_TX_DATA */
	h[1] = 0;
	h[2] = (uint8_t)RPM_LCID;
	h[3] = 0;
	memset(h + 4, 0, 4);        /* intent id: this edge is intentless */
	h[8] = (uint8_t)len;
	h[9] = (uint8_t)(len >> 8);
	h[10] = (uint8_t)(len >> 16);
	h[11] = (uint8_t)(len >> 24);
	memset(h + 12, 0, 4);       /* left */
	(void)rpm_tx(h, sizeof(h), data, len);
}

static uint32_t
rpm_rx_avail(void)
{
	uint32_t head = rpm_rd32(rpm_rx_off + 4);
	uint32_t tail = rpm_rd32(rpm_rx_off);

	return head >= tail ? head - tail : rpm_rx_len - tail + head;
}

static void
rpm_rx_peek(uint8_t *dst, uint32_t off, uint32_t n)
{
	uint32_t t = rpm_rd32(rpm_rx_off) + off;

	while (t >= rpm_rx_len) {
		t -= rpm_rx_len;
	}
	for (uint32_t i = 0; i < n; ) {
		uint32_t woff = t & ~3u;
		uint32_t w = rpm_rd32(rpm_rx_off + 8 + woff);
		uint32_t lane = t & 3u;

		while (lane < 4 && i < n) {
			dst[i++] = (uint8_t)(w >> (lane * 8));
			lane++;
			if (++t >= rpm_rx_len) {
				t = 0;
				break;
			}
		}
	}
}

static void
rpm_rx_advance(uint32_t n)
{
	uint32_t t = rpm_rd32(rpm_rx_off) + n;

	/* A garbage length must never leave the tail past the ring. */
	while (t >= rpm_rx_len) {
		t -= rpm_rx_len;
	}
	rpm_wr32(rpm_rx_off, t);
}

static void
rpm_poll(void)
{
	uint8_t h[16];

	/* Bounded: a malformed FIFO must not spin the WLAN thread forever. */
	for (unsigned parsed = 0; parsed < 16 && rpm_rx_avail() >= 8; parsed++) {
		uint16_t cmd;
		uint32_t p1, p2;

		rpm_rx_peek(h, 0, 8);
		cmd = (uint16_t)(h[0] | (h[1] << 8));
		p1 = (uint32_t)h[2] | ((uint32_t)h[3] << 8);
		p2 = (uint32_t)h[4] | ((uint32_t)h[5] << 8) |
		    ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
		if (cmd == 9 || cmd == 12) {
			uint32_t chunk, left, n;
			uint8_t buf[32];
			uint32_t c;

			if (rpm_rx_avail() < 16) {
				break;
			}
			rpm_rx_peek(h, 0, 16);
			chunk = (uint32_t)h[8] | ((uint32_t)h[9] << 8) |
			    ((uint32_t)h[10] << 16) | ((uint32_t)h[11] << 24);
			if (chunk > rpm_rx_len) {
				printf("SWEET RPM: bad chunk %u, drop fifo\n",
				    chunk);
				rpm_rx_advance(rpm_rx_avail());
				break;
			}
			left = (uint32_t)h[12] | ((uint32_t)h[13] << 8) |
			    ((uint32_t)h[14] << 16) | ((uint32_t)h[15] << 24);
			n = (16 + chunk + 7) & ~7u;
			if (rpm_rx_avail() < n) {
				break;
			}
			c = MIN(chunk, (uint32_t)sizeof(buf));
			memset(buf, 0, sizeof(buf));
			rpm_rx_peek(buf, 16, c);
			rpm_ack_cnt++;
			printf("SWEET RPM: ack #%u (%u B left %u): %02x%02x%02x%02x "
			    "%02x%02x%02x%02x %02x%02x%02x%02x\n", rpm_ack_cnt,
			    chunk, left, buf[0], buf[1], buf[2], buf[3],
			    buf[4], buf[5], buf[6], buf[7],
			    buf[8], buf[9], buf[10], buf[11]);
			rpm_rx_advance(n);
			continue;
		}
		switch (cmd) {
		case 0:         /* VERSION from the RPM */
			rpm_cmd(1, (uint16_t)p1, 0);    /* VERSION_ACK (intentless, features=0) */
			rpm_ver = TRUE;
			printf("SWEET RPM: rx VERSION %u features %x -> ACKed\n",
			    p1, p2);
			break;
		case 1:         /* VERSION_ACK */
			rpm_ver = TRUE;
			printf("SWEET RPM: rx VERSION_ACK %u features %x\n",
			    p1, p2);
			break;
		case 2: {       /* CMD_OPEN from the RPM: variable-length name! */
			char cname[32];
			uint32_t nlen = p2;
			uint32_t n = (8u + nlen + 7u) & ~7u;
			uint32_t clen = MIN(nlen, (uint32_t)sizeof(cname) - 1u);

			if (nlen > 64u || rpm_rx_avail() < n) {
				return;
			}
			memset(cname, 0, sizeof(cname));
			rpm_rx_peek((uint8_t *)cname, 8, clen);
			rpm_rx_advance(n);
			rpm_remote_open = TRUE;
			printf("SWEET RPM: rx OPEN rcid %u \"%s\" -> OPEN_ACK\n",
			    p1, cname);
			rpm_cmd(4, (uint16_t)p1, 0);    /* CMD_OPEN_ACK */
			continue;
		}
		case 4:         /* OPEN_ACK */
			rpm_open = TRUE;
			printf("SWEET RPM: rx OPEN_ACK lcid %u (p2 %x)\n", p1, p2);
			break;
		case 5: {       /* INTENT (not expected on this edge) */
			uint32_t n = (8 + 8 * p2 + 7) & ~7u;

			if (rpm_rx_avail() < n) {
				return;
			}
			rpm_rx_advance(n);
			continue;
		}
		case 3:
		case 6:
		case 11:
			break;
		default:
			printf("SWEET RPM: cmd %u p1 %x p2 %x\n", cmd, p1, p2);
			break;
		}
		rpm_rx_advance(8);
	}
}

/*
 * 0722: Real 28-byte RPM-SMD v0 request header (Linux drivers/soc/qcom/rpm-smd.c):
 *   [0..3]   service_type = 0x00716572 ("req\0")
 *   [4..7]   length       = 20 + data_len
 *   [8..11]  msg_id       = monotonic (>= 10 to stay above ABL's IDs)
 *   [12..15] set          = 0 (active) or 1 (sleep)
 *   [16..19] rsc_type     = "ldoa" / "clka"
 *   [20..23] rsc_id       = resource ID
 *   [24..27] data_len     = n * 12
 *   [28..]   KVPs: { key(u32), 4(u32), val(u32) }
 */
#define RPM_SMD_SVC_REQ   0x00716572u   /* "req\0" */

static boolean_t
rpm_request_ex(uint32_t rsc_type, uint32_t rsc_id, uint32_t set,
    const uint32_t *keys, const uint32_t *vals, unsigned n)
{
	uint8_t b[28 + 6 * 12];
	uint32_t o = 28, data_len, req_len, svc = RPM_SMD_SVC_REQ, id;

	if (n > 6) {
		return FALSE;
	}
	for (unsigned i = 0; i < n; i++) {
		uint32_t four = 4;

		memcpy(b + o, &keys[i], 4);
		memcpy(b + o + 4, &four, 4);
		memcpy(b + o + 8, &vals[i], 4);
		o += 12;
	}
	data_len = o - 28;
	req_len = 20 + data_len;
	if (rpm_msg_id < 10) {
		rpm_msg_id = 10;
	}
	id = ++rpm_msg_id;
	memcpy(b + 0, &svc, 4);
	memcpy(b + 4, &req_len, 4);
	memcpy(b + 8, &id, 4);
	memcpy(b + 12, &set, 4);
	memcpy(b + 16, &rsc_type, 4);
	memcpy(b + 20, &rsc_id, 4);
	memcpy(b + 24, &data_len, 4);
	return rpm_data(b, o), TRUE;
}

static boolean_t
rpm_request(uint32_t rsc_id, uint32_t set, const uint32_t *keys,
    const uint32_t *vals, unsigned n)
{
	printf("SWEET RPM: ldoa%u set %u: %u kvp(s)\n", rsc_id, set, n);
	return rpm_request_ex(RPM_RSC_LDOA, rsc_id, set, keys, vals, n);
}

/* Poll GIC SPI 168 (ID 200) for RPM GLINK RX messages up to max_ms. */
static void
rpm_wait_rx(vm_offset_t gicd, uint32_t max_ms, const volatile boolean_t *done_b,
    uint32_t want_acks)
{
	for (uint32_t i = 0; i < max_ms; i++) {
		uint32_t pend = *(volatile uint32_t *)(gicd + GICD_ISPENDR6);

		if ((pend & RPM_GIC_BIT) != 0) {
			*(volatile uint32_t *)(gicd + GICD_ICPENDR6) =
			    RPM_GIC_BIT;
			wlan_mb();
			rpm_poll();
		} else if ((i % 25u) == 24u && rpm_rx_avail() >= 8u) {
			rpm_poll();
		}
		if (done_b != NULL && *done_b) {
			break;
		}
		if (want_acks != 0 && rpm_ack_cnt >= want_acks) {
			break;
		}
		wlan_wait(1);
	}
}

static void
wlan_rails_on(void)
{
	uint32_t magic, count, i, rpm_en = 1;
	vm_offset_t gicd;

	if (rpm_rails_done) {
		return;
	}
	rpm_rails_done = TRUE;
	(void)PE_parse_boot_argn("sweetwlan_rpm", &rpm_en, sizeof(rpm_en));
	if (rpm_en == 0) {
		printf("SWEET RPM: skipped (sweetwlan_rpm=0)\n");
		return;
	}
	/* Let AOSS/RPM settle after AUTH_COMPLETE and flush console before touching MSGRAM. */
	wlan_wait(3000);
	/*
	 * 0723: Map RPM MSGRAM (0x778000, 28 KiB) as Device-nGnRE (ml_io_map),
	 * matching Linux qcom_glink_rpm.c devm_ioremap(). All accesses use
	 * strict 32-bit rpm_rd32()/rpm_wr32(), avoiding speculative Kryo 260
	 * Normal-NC bursts that caused AOSS SErrors under ml_io_map_wcomb().
	 */
	rpm_va = ml_io_map(RPM_MSGRAM_PA, RPM_MSGRAM_SIZE);
	if (rpm_va == 0) {
		printf("SWEET RPM: msgram map failed\n");
		return;
	}
	magic = rpm_rd32(RPM_TOC_OFF);
	count = rpm_rd32(RPM_TOC_OFF + 4);
	printf("SWEET RPM: Device-nGnRE toc magic %x count %u\n", magic, count);
	if (magic != RPM_TOC_MAGIC || count > 20) {
		printf("SWEET RPM: bad TOC\n");
		return;
	}
	for (i = 0; i < count; i++) {
		uint32_t id = rpm_rd32(RPM_TOC_OFF + 8 + i * 12);
		uint32_t off = rpm_rd32(RPM_TOC_OFF + 12 + i * 12);
		uint32_t sz = rpm_rd32(RPM_TOC_OFF + 16 + i * 12);

		if (off + 8 + sz > RPM_MSGRAM_SIZE) {
			continue;
		}
		if (id == RPM_FIFO_AP2R) {
			rpm_tx_off = off;
			rpm_tx_len = sz;
		} else if (id == RPM_FIFO_R2AP) {
			rpm_rx_off = off;
			rpm_rx_len = sz;
		}
	}
	printf("SWEET RPM: tx %x+%x rx %x+%x raw tx %x/%x rx %x/%x\n",
	    rpm_tx_off, rpm_tx_len, rpm_rx_off, rpm_rx_len,
	    rpm_rd32(rpm_tx_off), rpm_rd32(rpm_tx_off + 4),
	    rpm_rd32(rpm_rx_off), rpm_rd32(rpm_rx_off + 4));
	if (rpm_tx_len == 0 || rpm_rx_len == 0) {
		printf("SWEET RPM: FIFOs not found\n");
		return;
	}
	gicd = ml_io_map(GICD_PA, GICD_SIZE);
	if (gicd == 0) {
		printf("SWEET RPM: GICD map failed\n");
		return;
	}
	/*
	 * 0723: Mask SPI 168 (ID 200) via GICD_ICENABLER6 BEFORE reconfiguring
	 * GICD_ICFGR12 to edge-triggered, and clear any stale pending latch.
	 * Keeping SPI 168 disabled prevents an unhandled XNU IRQ while still
	 * latching every RPM edge in GICD_ISPENDR6 for our poll loop.
	 */
	{
		uint32_t c;

		*(volatile uint32_t *)(gicd + GICD_ICENABLER6) = RPM_GIC_BIT;
		wlan_mb();
		c = *(volatile uint32_t *)(gicd + GICD_ICFGR12);
		*(volatile uint32_t *)(gicd + GICD_ICFGR12) =
		    (c & ~0x30000u) | 0x20000u;
		*(volatile uint32_t *)(gicd + GICD_ICPENDR6) = RPM_GIC_BIT;
		wlan_mb();
		printf("SWEET RPM: gic icfgr12 %x -> %x pend %x\n", c,
		    *(volatile uint32_t *)(gicd + GICD_ICFGR12),
		    *(volatile uint32_t *)(gicd + GICD_ISPENDR6));
	}
	/* Flush the diagnostic lines to eMMC before the first RPM write/kick. */
	wlan_wait(1500);

	/*
	 * Exact Linux qcom_glink_rpm.c probe sequence:
	 *   1. Reset tx.head = 0 and rx.tail = 0 (lines 342-343).
	 *   2. Send CMD_VERSION(v1, features=0) and wait for VERSION/ACK.
	 *   3. Send CMD_OPEN(lcid=1, "rpm_requests") and wait for OPEN_ACK
	 *      (while ACKing RPM's own CMD_OPEN in rpm_poll).
	 *   4. Send each WCN3990 RPM-SMD v0 ("req\0") vote serially with ACK.
	 */
	rpm_wr32(rpm_tx_off + 4, 0);
	rpm_wr32(rpm_rx_off, 0);
	printf("SWEET RPM: step1 VERSION(1,0)\n");
	rpm_cmd(0, 1, 0);
	rpm_wait_rx(gicd, 1000, &rpm_ver, 0);
	printf("SWEET RPM: step1 done ver=%u tx %x/%x rx %x/%x\n", rpm_ver,
	    rpm_rd32(rpm_tx_off), rpm_rd32(rpm_tx_off + 4),
	    rpm_rd32(rpm_rx_off), rpm_rd32(rpm_rx_off + 4));
	wlan_wait(1200);

	{
		uint8_t open[32];
		uint32_t name_len = sizeof(RPM_CHAN);
		uint32_t olen = (8u + name_len + 7u) & ~7u;

		memset(open, 0, sizeof(open));
		open[0] = 2;            /* CMD_OPEN */
		open[2] = (uint8_t)RPM_LCID;
		open[4] = (uint8_t)name_len;
		memcpy(open + 8, RPM_CHAN, name_len);
		printf("SWEET RPM: step2 OPEN %s (%u B)\n", RPM_CHAN, olen);
		(void)rpm_tx(open, olen, NULL, 0);
		rpm_wait_rx(gicd, 1000, &rpm_open, 0);
		/* Give RPM a brief window to also send its remote OPEN if it hasn't yet. */
		if (!rpm_remote_open) {
			rpm_wait_rx(gicd, 100, &rpm_remote_open, 0);
		}
		printf("SWEET RPM: step2 done open=%u ropen=%u tx %x/%x rx %x/%x\n",
		    rpm_open, rpm_remote_open,
		    rpm_rd32(rpm_tx_off), rpm_rd32(rpm_tx_off + 4),
		    rpm_rd32(rpm_rx_off), rpm_rd32(rpm_rx_off + 4));
	}
	wlan_wait(1200);

	{
		/*
		 * 0724: Linux qcom_smd-regulator.c + clk-smd-rpm.c vote swen=1 (software
		 * enable) + uv on all 4 WCN3990 supplies (ldoa5 0.848V, ldoa9 1.8V,
		 * ldoa6 1.304V, ldoa19 3.312V) and swen=1 + pccb=1 on clka4 (RF_CLK1).
		 * Run #540 proved pcen=2 alone left WCN3990 unpowered (TFTP stalled at
		 * ~492 KB once modem's internal staging buffer filled).
		 */
		uint32_t kc[2] = { RPM_KEY_SWEN, RPM_KEY_PCCB };
		uint32_t vc[2] = { 1, 1 };
		uint32_t ksw[2] = { RPM_KEY_SWEN, RPM_KEY_UV };
		uint32_t k4[4] = { RPM_KEY_SWEN, RPM_KEY_PCEN, RPM_KEY_PCMD, RPM_KEY_UV };
		uint32_t v5[2] = { 1, 848000 };
		uint32_t v9[4] = { 1, 2, 2, 1800000 };
		uint32_t v6[4] = { 1, 2, 2, 1304000 };
		uint32_t v19[4] = { 1, 2, 2, 3312000 };
		uint32_t want;

		want = rpm_ack_cnt + 1u;
		(void)rpm_request(5, RPM_SET_ACTIVE, ksw, v5, 2);
		rpm_wait_rx(gicd, 250, NULL, want);

		want = rpm_ack_cnt + 1u;
		(void)rpm_request(9, RPM_SET_ACTIVE, k4, v9, 4);
		rpm_wait_rx(gicd, 250, NULL, want);

		want = rpm_ack_cnt + 1u;
		(void)rpm_request(6, RPM_SET_ACTIVE, k4, v6, 4);
		rpm_wait_rx(gicd, 250, NULL, want);

		want = rpm_ack_cnt + 1u;
		(void)rpm_request(19, RPM_SET_ACTIVE, k4, v19, 4);
		rpm_wait_rx(gicd, 250, NULL, want);

		printf("SWEET RPM: step3 clka4 active swen=1 pccb=1\n");
		want = rpm_ack_cnt + 1u;
		(void)rpm_request_ex(RPM_RSC_CLK_BUF_A, 4, RPM_SET_ACTIVE,
		    kc, vc, 2);
		rpm_wait_rx(gicd, 250, NULL, want);

		printf("SWEET RPM: step3 clka4 sleep swen=1 pccb=1\n");
		want = rpm_ack_cnt + 1u;
		(void)rpm_request_ex(RPM_RSC_CLK_BUF_A, 4, RPM_SET_SLEEP,
		    kc, vc, 2);
		rpm_wait_rx(gicd, 250, NULL, want);

		/*
		 * 0741: 1:1 Linux clk-smd-rpm.c (sdm660_aggre2_noc_clk -> aggre2_noc_smmu_clk).
		 * arm,smmu-anoc2@16c0000 requires QCOM_SMD_RPM_AGGR_CLK id=2 at 1000 KHz
		 * before any context bank register write; without this vote, CB writes wedge.
		 */
		{
			uint32_t kag[1] = { RPM_KEY_KHZ };
			uint32_t vag[1] = { 1000u };
			printf("SWEET RPM: step3 aggre2_noc_clk (aggr id=2) active+sleep 1000 KHz\n");
			want = rpm_ack_cnt + 1u;
			(void)rpm_request_ex(RPM_RSC_AGGR_CLK, 2, RPM_SET_ACTIVE, kag, vag, 1);
			rpm_wait_rx(gicd, 250, NULL, want);
			want = rpm_ack_cnt + 1u;
			(void)rpm_request_ex(RPM_RSC_AGGR_CLK, 2, RPM_SET_SLEEP, kag, vag, 1);
			rpm_wait_rx(gicd, 250, NULL, want);
		}
	}
	printf("SWEET RPM: votes done acks=%u tx %x/%x rx %x/%x\n", rpm_ack_cnt,
	    rpm_rd32(rpm_tx_off), rpm_rd32(rpm_tx_off + 4),
	    rpm_rd32(rpm_rx_off), rpm_rd32(rpm_rx_off + 4));
	printf("SWEET RPM: rails voted\n");
	wlan_wait(1200);
}

/* =========================================================================
 * 0725: WCN3990 SNOC Radio Stack + ANOC2 SMMU Identity + en0/Apple80211
 * Activated when boot-arg sweetwlan >= 4 (sweetwlan <= 3 unchanged).
 * ========================================================================= */

#define WLAN_DMA_POOL_SIZE      (8u * 1024u * 1024u)
#define CB_CLONE_CBAR           0x0001f000u     /* S1_TRANS_S2_FAULT, S1_MEMATTR WB */
#define CB_CLONE_CBA2R          0x00000001u     /* VA64 */
#define CB_CLONE_SCTLR          0x000000e0u     /* CFCFG|CFIE|CFRE, M=0: identity */

#define GICD_ICENABLER13        0x1b4u          /* INTIDs 416..447; bits 29..31 = 445..447 (SPI 413..415) */
#define GICD_ICENABLER14        0x1b8u          /* INTIDs 448..479; bits 0..2,4..9 = 448..450,452..457 */
#define GICD_ISPENDR13          0x234u
#define GICD_ISPENDR14          0x238u
#define GICD_CE_MASK13          0xE0000000u     /* SPIs 413..415 */
#define GICD_CE_MASK14          0x000003F7u     /* SPIs 416..418, 420..425 (419 skipped) */

static uint32_t g_ms;
static vm_offset_t wlan_gicd_va;
static uint8_t *wlan_pool_va;
static uint64_t wlan_pool_pa;
static uint32_t wlan_pool_off;
static uint32_t wlan_pool_size;

static inline void
mb(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t
r32(volatile uint8_t *b, uint32_t o)
{
	return *(volatile uint32_t *)(b + o);
}

static inline void
w32(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	mb();
	*(volatile uint32_t *)(b + o) = v;
}

#define LOG(fmt, ...) printf("SWEET WLAN: " fmt "\n", ##__VA_ARGS__)

static uint32_t
gicd_ce_pending(void)
{
	if (wlan_gicd_va == 0) {
		return 0;
	}
	return (wlan_rd(wlan_gicd_va, GICD_ISPENDR13) & GICD_CE_MASK13) |
	       (wlan_rd(wlan_gicd_va, GICD_ISPENDR14) & GICD_CE_MASK14);
}

static void
wlan_mask_ce_spis(void)
{
	if (wlan_gicd_va == 0) {
		wlan_gicd_va = ml_io_map(GICD_PA, 0x1000u);
	}
	if (wlan_gicd_va == 0) {
		printf("SWEET WLAN: GICD map failed for CE SPI mask\n");
		return;
	}
	*(volatile uint32_t *)(wlan_gicd_va + GICD_ICENABLER13) = GICD_CE_MASK13;
	*(volatile uint32_t *)(wlan_gicd_va + GICD_ICENABLER14) = GICD_CE_MASK14;
	mb();
	printf("SWEET WLAN: masked 12 WCN3990 CE SPIs (413-418,420-425)\n");
}

static bool
wlan_pool_ensure(void)
{
	/*
	 * 0739: Never call ml_io_map_wcomb() for multi-MiB DMA pools — XNU's
	 * io_submap is only 8 MiB total for the whole kernel, so mapping 8 MiB
	 * in io_submap deadlocked boot before mountroot(). Allocate write-combined
	 * contiguous RAM via IOBufferMemoryDescriptor in kernel_map (262 GiB)
	 * with zero io_submap consumption.
	 */
	static const uint32_t sizes[] = {
		6u * 1024u * 1024u, 4u * 1024u * 1024u, 2u * 1024u * 1024u
	};
	void *va = NULL;
	uint64_t pa = 0;
	uint32_t got = 0;

	if (wlan_pool_va != NULL) {
		return true;
	}
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		va = lavender_alloc_wcomb_pool(sizes[i], &pa);
		if (va != NULL) {
			got = sizes[i];
			break;
		}
	}
	if (va == NULL || got == 0) {
		printf("SWEET WLAN: contiguous WCOMB DMA pool alloc failed (6/4/2 MiB)\n");
		return false;
	}
	flush_dcache64((addr64_t)pa, got, TRUE);
	wlan_pool_pa = pa;
	wlan_pool_va = (uint8_t *)va;
	wlan_pool_size = got;
	wlan_pool_off = 0;
	printf("SWEET WLAN: DMA pool %u MiB PA %llx (kernel_map WCOMB)\n",
	    got >> 20, (unsigned long long)wlan_pool_pa);
	return true;
}

static void *
pool_alloc(uint64_t size, uint64_t *pa)
{
	uint32_t align = size >= 4096u ? 4096u : 64u;
	uint32_t off;

	if (!wlan_pool_ensure()) {
		return NULL;
	}
	off = (wlan_pool_off + align - 1u) & ~(align - 1u);
	if (off + size > wlan_pool_size) {
		printf("SWEET WLAN: DMA pool exhausted (need %llu, used %u/%u)\n",
		    (unsigned long long)size, off, wlan_pool_size);
		return NULL;
	}
	wlan_pool_off = off + (uint32_t)size;
	bzero(wlan_pool_va + off, (size_t)size);
	mb();
	if (pa != NULL) {
		*pa = wlan_pool_pa + off;
	}
	return wlan_pool_va + off;
}

static bool
smmu_sid_match(uint32_t smr, uint32_t sid, uint32_t mask)
{
	uint32_t id = smr & 0xFFFFu, m = (smr >> 16) & 0x7FFFu;
	return ((id ^ sid) & ~(m | mask) & 0x7FFFu) == 0;
}

static bool
anoc2_smmu_identity(uint32_t sid, uint32_t mask, const char *name)
{
	volatile uint8_t *s = (volatile uint8_t *)ml_io_map(ANOC2_PA, ANOC2_SIZE);
	uint32_t cr0, id0, id1, nsmr, ncb, psize, npage;
	uint32_t slot = ~0u, cb = ~0u, smr, s2cr, n;
	uint64_t used = 0, pt_pa = 0;
	volatile uint8_t *gr1, *cbp;
	volatile uint64_t *pt;
	bool ok;

	if (s == NULL) {
		printf("SWEET WLAN: ANOC2 SMMU map failed\n");
		return false;
	}
	cr0 = r32(s, 0x0);
	id0 = r32(s, 0x20);
	id1 = r32(s, 0x24);
	nsmr = id0 & 0xFFu;
	ncb = id1 & 0xFFu;
	psize = (id1 & (1u << 31)) ? 0x10000u : 0x1000u;
	npage = 1u << (((id1 >> 28) & 7u) + 1u);
	printf("SWEET WLAN: anoc2 smmu sCR0 %08x ID0 %08x ID1 %08x: %u SMRs, %u CBs, page %x x%u\n",
	    cr0, id0, id1, nsmr, ncb, psize, npage);
	for (uint32_t i = 0; i < nsmr && i < 128u; i++) {
		smr = r32(s, 0x800u + 4u * i);
		if ((smr >> 31) != 0) {
			s2cr = r32(s, 0xC00u + 4u * i);
			printf("SWEET WLAN: anoc2 SMR[%u]=%08x S2CR=%08x\n", i, smr, s2cr);
			if (smmu_sid_match(smr, sid, mask)) {
				slot = i;
			}
			if (((s2cr >> 16) & 3u) == 0) {
				used |= 1ull << (s2cr & 0x3Fu);
			}
		} else if (slot == ~0u) {
			slot = i;
		}
	}
	if (slot == ~0u) {
		printf("SWEET WLAN: anoc2 smmu no free SMR (nsmr %u)\n", nsmr);
		return false;
	}
	/*
	 * 0737: NEVER write GR0 0x70 (sTLBGSYNC) on SDM660 qcom,smmu-v2 — it
	 * wedges the bus/thread. Test S2CR BYPASS directly like lavender_gpu.c,
	 * then fall back to a Stage-1 1:1 identity page table (M=1) on the top
	 * unused context bank using per-CB TLBIALL/TLBSYNC.
	 */
	printf("SWEET WLAN: anoc2 %s trying BYPASS on SMR%u (sid %x mask %x)\n",
	    name, slot, sid, mask);
	w32(s, 0x800u + 4u * slot, (1u << 31) | (mask << 16) | sid);
	w32(s, 0xC00u + 4u * slot, (1u << 16));
	mb();
	smr = r32(s, 0x800u + 4u * slot);
	s2cr = r32(s, 0xC00u + 4u * slot);
	if ((smr >> 31) != 0 && smmu_sid_match(smr, sid, mask) &&
	    ((s2cr >> 16) & 3u) == 1u) {
		printf("SWEET WLAN: anoc2 %s BYPASS SMR%u: SMR %08x S2CR %08x -> OK\n",
		    name, slot, smr, s2cr);
		return true;
	}
	/*
	 * 0740: Per lavender_dtb.bin (/soc/qcom,icnss@18800000), WCN3990 uses
	 * qcom,smmu-s1-bypass on arm,smmu-anoc2@16c0000 (S1 CB with SCTLR.M=0).
	 * CB20 (0739) and CB4 (0731) hung the bus; use CB0 (lowest unused HLOS
	 * bank, irq[2] in DTB) in S1-bypass mode with zero page tables / TLBSYNC.
	 */
	(void)pt; (void)pt_pa; (void)n;
	printf("SWEET WLAN: anoc2 %s bypass readback SMR %08x S2CR %08x, trying S1-bypass on CB0\n",
	    name, smr, s2cr);
	for (uint32_t i = 0; i < ncb && i < 64u; i++) {
		if ((used & (1ull << i)) == 0) {
			cb = i;
			break;
		}
	}
	if (cb == ~0u || (uint64_t)(npage + cb + 1u) * psize > ANOC2_SIZE) {
		printf("SWEET WLAN: anoc2 smmu no free CB (slot %u cb %u)\n", slot, cb);
		return false;
	}
	gr1 = s + psize;
	cbp = s + (uint64_t)npage * psize + (uint64_t)cb * psize;
	/*
	 * 0741: 1:1 Linux drivers/iommu/arm-smmu.c arm_smmu_write_context_bank()
	 * for DOMAIN_ATTR_S1_BYPASS (non-coherent):
	 *   CBA2R = RW64_64BIT (1)
	 *   CBAR  = S1_TRANS_S2_BYPASS (1<<16) | MEMATTR_WB (0xf<<12) | BPSHCFG_NSH (3<<8)
	 *   SCTLR = TRE | AFE | CFRE | CFIE | S1_ASIDPNE | SHCFG_NSH (3<<22), M=0
	 *   S2CR  = TYPE_TRANS (0<<16) | SHCFG_NSH (3<<8) | cb
	 */
	printf("SWEET WLAN: anoc2 S1-bypass CB%u off %#llx: writing CBA2R+CBAR\n",
	    cb, (unsigned long long)((uint64_t)npage * psize + (uint64_t)cb * psize));
	w32(gr1, 0x800u + 4u * cb, 1u);
	w32(gr1, 0x000u + 4u * cb, (1u << 16) | (0xfu << 12) | (3u << 8));
	mb();
	printf("SWEET WLAN: anoc2 CB%u CBAR=%08x, writing SCTLR (M=0 bypass)\n",
	    cb, r32(gr1, 0x000u + 4u * cb));
	w32(cbp, 0x58u, 0xFFFFFFFFu);
	w32(cbp, 0x0u, (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6) | (1u << 12) | (3u << 22));
	mb();
	w32(s, 0xC00u + 4u * slot, (3u << 8) | cb);
	w32(s, 0x800u + 4u * slot, (1u << 31) | (mask << 16) | sid);
	mb();
	smr = r32(s, 0x800u + 4u * slot);
	s2cr = r32(s, 0xC00u + 4u * slot);
	ok = (smr >> 31) != 0 && smmu_sid_match(smr, sid, mask) &&
	     ((s2cr >> 16) & 3u) == 0 && (s2cr & 0x3Fu) == cb;
	printf("SWEET WLAN: anoc2 %s S1-bypass (sid %x mask %x) CB%u SMR%u: SMR %08x S2CR %08x SCTLR %08x -> %s\n",
	    name, sid, mask, cb, slot, smr, s2cr, r32(cbp, 0x0u), ok ? "OK" : "NOT as written");
	return ok;
}

static void wmi_rx(const uint8_t *d, uint32_t len);
static void htt_rx(const uint8_t *p, uint32_t len);
static void htt_tx_compl(const uint8_t *p, uint32_t len);
static void w_join_event(uint32_t id, const uint8_t *t, uint32_t len);
static void w_join_end(int result);
static bool ce_start(void);

/* ---------------- copy engines (ath10k ce.c, WCN3990: 64-bit descriptors, shadow regs, RRI in DDR) */

#define CE_PA               (0x18800000ull + 0x240000)
#define CE_COUNT            12
#define SHADOW_PA           (0x18800000ull + 0x32000)
#define SR_BASE_LO          0x00
#define SR_BASE_HI          0x04
#define SR_SIZE             0x08
#define DR_BASE_LO          0x0C
#define DR_BASE_HI          0x10
#define DR_SIZE             0x14
#define CTRL1               0x18
#define SR_WR_IDX           0x3C
#define DR_WR_IDX           0x40
#define CUR_SRRI            0x44
#define CUR_DRRI            0x48
#define SRC_WM              0x4C
#define DST_WM              0x50
#define WRAP_RRI_LO         0xC004
#define WRAP_RRI_HI         0xC008
#define CTRL1_DMAX          0x0000FFFFu
#define CTRL1_SRC_SWAP      (1u << 17)
#define CTRL1_DST_SWAP      (1u << 18)
#define CTRL1_RRI_UPD       (1u << 19)
#define ADDR_HI_MASK        0x1Fu
#define ATTR_DIS_INTR       0x08
#define RX_BUF_SIZE         2048
#define RX_POST             32
#define TX_SLOTS_MAX        64

struct ce_desc { uint64_t addr; uint16_t nbytes, flags; uint32_t toeplitz; } __attribute__((packed));
struct ce_attr { uint16_t src_n, src_max, dst_n, flags; };

/* host_ce_config_wlan (ath10k snoc.c) */
static const struct ce_attr ce_attr[CE_COUNT] = {
	{ 16, 2048, 0, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 64, 0 }, { 32, 2048, 0, 0 },
	{ 2048, 256, 0, ATTR_DIS_INTR }, { 0, 512, 512, 0 }, { 0, 0, 0, 0 }, { 2, 2048, 2, 0 },
	{ 0, 2048, 128, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 },
};

struct ce_state {
	volatile struct ce_desc *src, *dst;
	uint64_t src_pa, dst_pa, rx_pa, tx_pa;
	uint32_t src_n, dst_n, src_wr, dst_wr, dst_sw;
	uint8_t *rx_buf, *tx_buf;
	uint32_t rx, tx, tx_full;
};
static struct ce_state ce[CE_COUNT];
static volatile uint8_t *ce_regs, *ce_shadow;
static volatile uint32_t *ce_rri;
static uint64_t ce_rri_pa;
static bool ce_up;

static bool ce_host_rx(uint32_t c) { return ce_attr[c].dst_n != 0 && c != 7; }
static bool ce_host_tx(uint32_t c) { return c == 0 || c == 3 || c == 4; }
static uint32_t ce_tx_slots(uint32_t c) { return MIN(ce[c].src_n, (uint32_t)TX_SLOTS_MAX); }
static uint32_t ce_tx_sz(uint32_t c) { return ce_attr[c].src_max; }
static uint32_t pow2(uint32_t n) { uint32_t p = 1; while (p < n) { p <<= 1; } return p; }
static uint32_t ce_rd(uint32_t c, uint32_t o) { return r32(ce_regs, c * 0x1000 + o); }
static void ce_wr(uint32_t c, uint32_t o, uint32_t v) { w32(ce_regs, c * 0x1000 + o, v); }

static void
ce_post(uint32_t c)
{
	struct ce_state *s = &ce[c];
	uint32_t slot = s->dst_wr;
	s->dst[slot].addr = s->rx_pa + (uint64_t)(slot % RX_POST) * RX_BUF_SIZE;
	s->dst[slot].nbytes = 0;
	s->dst_wr = (slot + 1) & (s->dst_n - 1);
}

static bool
ce_start(void)
{
	uint64_t off = 0x1000, pa = 0;              /* RRI in the first page */

	if (ce_up) {
		return true;
	}
	ce_regs = (volatile uint8_t *)ml_io_map(CE_PA, (CE_COUNT + 1) * 0x1000);
	ce_shadow = (volatile uint8_t *)ml_io_map(SHADOW_PA, 0x1000);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		ce[c].src_n = ce_attr[c].src_n ? pow2(ce_attr[c].src_n) : 0;
		ce[c].dst_n = ce_attr[c].dst_n ? pow2(ce_attr[c].dst_n) : 0;
		off += ((uint64_t)ce[c].src_n * sizeof(struct ce_desc) + 0xfff) & ~0xfffull;
		off += ((uint64_t)ce[c].dst_n * sizeof(struct ce_desc) + 0xfff) & ~0xfffull;
		off += ce_host_rx(c) ? RX_POST * RX_BUF_SIZE : 0;
		off += ce_host_tx(c) ? ce_tx_slots(c) * ce_tx_sz(c) : 0;
	}
	uint8_t *va = (uint8_t *)pool_alloc(off, &pa);
	if (ce_regs == NULL || ce_shadow == NULL || va == NULL) {
		LOG("ce: map/alloc failed (%llu bytes)", off);
		return false;
	}
	LOG("ce: host memory %llx + %llx", pa, off);
	ce_rri = (volatile uint32_t *)va;
	ce_rri_pa = pa;
	off = 0x1000;
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (s->src_n != 0) {
			s->src = (volatile struct ce_desc *)(va + off);
			s->src_pa = pa + off;
			off += ((uint64_t)s->src_n * sizeof(struct ce_desc) + 0xfff) & ~0xfffull;
		}
		if (s->dst_n != 0) {
			s->dst = (volatile struct ce_desc *)(va + off);
			s->dst_pa = pa + off;
			off += ((uint64_t)s->dst_n * sizeof(struct ce_desc) + 0xfff) & ~0xfffull;
		}
		if (ce_host_rx(c)) {
			s->rx_buf = va + off;
			s->rx_pa = pa + off;
			off += RX_POST * RX_BUF_SIZE;
		}
		if (ce_host_tx(c)) {
			s->tx_buf = va + off;
			s->tx_pa = pa + off;
			off += ce_tx_slots(c) * ce_tx_sz(c);
		}
	}
	/* the CE writes its read indices to ce_rri[ce] (src [15:0], dst [31:16]) */
	w32(ce_regs, WRAP_RRI_LO, (uint32_t)ce_rri_pa);
	w32(ce_regs, WRAP_RRI_HI, (uint32_t)(ce_rri_pa >> 32) & ADDR_HI_MASK);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		ce_wr(c, CTRL1, ce_rd(c, CTRL1) | CTRL1_RRI_UPD);
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (s->src_n != 0) {                    /* ath10k_ce_init_src_ring */
			s->src_wr = ce_rd(c, SR_WR_IDX) & (s->src_n - 1);
			ce_wr(c, SR_BASE_LO, (uint32_t)s->src_pa);
			ce_wr(c, SR_BASE_HI, (uint32_t)(s->src_pa >> 32) & ADDR_HI_MASK);
			ce_wr(c, SR_SIZE, s->src_n);
			ce_wr(c, CTRL1, (ce_rd(c, CTRL1) & ~(CTRL1_DMAX | CTRL1_SRC_SWAP)) | ce_attr[c].src_max);
			ce_wr(c, SRC_WM, s->src_n);
		}
		if (s->dst_n != 0) {                    /* ath10k_ce_init_dest_ring */
			s->dst_sw = ce_rd(c, CUR_DRRI) & (s->dst_n - 1);
			s->dst_wr = ce_rd(c, DR_WR_IDX) & (s->dst_n - 1);
			ce_wr(c, DR_BASE_LO, (uint32_t)s->dst_pa);
			ce_wr(c, DR_BASE_HI, (ce_rd(c, DR_BASE_HI) & ~ADDR_HI_MASK) | ((uint32_t)(s->dst_pa >> 32) & ADDR_HI_MASK));
			ce_wr(c, DR_SIZE, s->dst_n);
			ce_wr(c, CTRL1, ce_rd(c, CTRL1) & ~CTRL1_DST_SWAP);
			ce_wr(c, DST_WM, s->dst_n);
		}
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {   /* ath10k_snoc_rx_post */
		if (!ce_host_rx(c)) {
			continue;
		}
		for (uint32_t i = 0; i < RX_POST; i++) {
			ce_post(c);
		}
		mb();
		ce_wr(c, DR_WR_IDX, ce[c].dst_wr);
	}
	ce_up = true;
	LOG("t=%u ms: ce: %u rings programmed, rx posted", g_ms, CE_COUNT);
	return true;
}

static void htc_rx(uint32_t c, const uint8_t *d, uint32_t len);

static bool
ce_poll(void)
{
	bool any = false;
	if (!ce_up) {
		return false;
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (!ce_host_rx(c)) {
			continue;
		}
		for (int k = 0; k < 16; k++) {
			uint32_t slot = s->dst_sw, n = s->dst[slot].nbytes;
			if (n == 0) {
				break;
			}
			mb();                               /* payload after the descriptor */
			s->dst[slot].nbytes = 0;
			s->dst_sw = (slot + 1) & (s->dst_n - 1);
			s->rx++;
			htc_rx(c, s->rx_buf + (slot % RX_POST) * RX_BUF_SIZE, n);
			ce_post(c);
			mb();
			ce_wr(c, DR_WR_IDX, s->dst_wr);
			any = true;
		}
	}
	return any;
}

static bool
ce_send(uint32_t c, const void *data, uint32_t len, uint32_t transfer_id)
{
	if (!ce_up || c >= CE_COUNT || !ce_host_tx(c) || len > ce_tx_sz(c)) {
		return false;
	}
	struct ce_state *s = &ce[c];
	uint32_t mask = s->src_n - 1, sw = ce_rri[c] & 0xFFFF;
	if (((sw - 1 - s->src_wr) & mask) == 0 || ((s->src_wr - sw) & mask) >= ce_tx_slots(c) - 1) {
		s->tx_full++;
		return false;
	}
	uint32_t slot = s->src_wr;
	memcpy(s->tx_buf + (slot % ce_tx_slots(c)) * ce_tx_sz(c), data, len);
	volatile struct ce_desc *d = &s->src[slot];
	d->addr = s->tx_pa + (uint64_t)(slot % ce_tx_slots(c)) * ce_tx_sz(c);
	d->nbytes = (uint16_t)len;
	d->flags = (uint16_t)((transfer_id << 4) & 0xFFF0);
	d->toeplitz = 0;
	s->src_wr = (slot + 1) & mask;
	s->tx++;
	mb();
	*(volatile uint32_t *)(ce_shadow + 4 * c) = s->src_wr;
	mb();
	return true;
}

/* ---------------- HTC (ath10k htc.c) */

#define HTC_MSG_READY       1
#define HTC_MSG_CONNECT     2
#define HTC_MSG_CONNECT_RESP 3
#define HTC_MSG_SETUP_COMPLETE_EX 5
#define HTC_FLAG_NEED_CREDIT_UPDATE 0x01
#define HTC_FLAG_TRAILER    0x02
#define HTC_CONN_NO_CREDIT_FLOW 0x0008
#define SVC_RSVD_CTRL       0x0001
#define SVC_WMI_CONTROL     0x0100
#define SVC_HTT_DATA        0x0300
#define EP_MAX              8

struct htc_hdr { uint8_t eid, flags; uint16_t len; uint8_t trailer, seq; uint16_t pad; } __attribute__((packed));
struct htc_ep { uint16_t svc, max_msg; uint8_t ul, dl, seq, credits; bool up, credit_flow; uint32_t rx; };
static struct htc_ep ep[EP_MAX];
static uint8_t wmi_eid = 0xFF, htt_eid = 0xFF;
static bool htc_ready, htc_setup;

static bool
htc_send(uint8_t eid, const void *payload, uint32_t len)
{
	static uint8_t buf[2048];
	struct htc_hdr *h = (struct htc_hdr *)buf;
	if (eid >= EP_MAX || len + sizeof(*h) > sizeof(buf)) {
		return false;
	}
	struct htc_ep *e = &ep[eid];
	if (e->credit_flow) {
		if (e->credits == 0) {
			return false;
		}
		e->credits--;
	}
	bzero(h, sizeof(*h));
	h->eid = eid;
	h->len = (uint16_t)len;
	h->flags = e->credit_flow ? HTC_FLAG_NEED_CREDIT_UPDATE : 0;
	h->seq = e->seq++;
	memcpy(buf + sizeof(*h), payload, len);
	if (!ce_send(e->ul, buf, (uint32_t)sizeof(*h) + len, eid)) {
		LOG("htc: send on ep %u (ce%u) FAILED", eid, e->ul);
		return false;
	}
	return true;
}

static void
htc_connect(uint16_t svc)
{
	uint8_t m[8] = { 0 };
	uint16_t id = HTC_MSG_CONNECT, flags = svc == SVC_WMI_CONTROL ? (uint16_t)(1u << 8) : HTC_CONN_NO_CREDIT_FLOW;
	memcpy(m, &id, 2);
	memcpy(m + 2, &svc, 2);
	memcpy(m + 4, &flags, 2);
	htc_send(0, m, sizeof(m));
}

/* WMI waits here while the endpoint has no credit */
#define WMIQ_LEN 6
#define WMIQ_MAX 2040
static uint8_t wmiq[WMIQ_LEN][WMIQ_MAX];
static uint16_t wmiq_len[WMIQ_LEN];
static uint32_t wmiq_head, wmiq_tail;

static void
wmiq_pump(void)
{
	while (wmiq_head != wmiq_tail && wmi_eid != 0xFF && ep[wmi_eid].credits != 0) {
		uint32_t i = wmiq_head % WMIQ_LEN;
		if (!htc_send(wmi_eid, wmiq[i], wmiq_len[i])) {
			break;
		}
		wmiq_head++;
	}
}

static bool
htc_wmi_send(const void *data, uint32_t len)
{
	if (wmi_eid == 0xFF || len > WMIQ_MAX) {
		return false;
	}
	if (wmiq_head == wmiq_tail && ep[wmi_eid].credits != 0) {
		return htc_send(wmi_eid, data, len);
	}
	if (wmiq_tail - wmiq_head >= WMIQ_LEN) {
		LOG("htc: wmi queue full, message dropped");
		return false;
	}
	uint32_t i = wmiq_tail++ % WMIQ_LEN;
	memcpy(wmiq[i], data, len);
	wmiq_len[i] = (uint16_t)len;
	return true;
}

static void wmi_rx(const uint8_t *d, uint32_t len);
static void htt_rx(const uint8_t *p, uint32_t len);

static void
htc_rx(uint32_t c, const uint8_t *d, uint32_t len)
{
	const struct htc_hdr *h = (const struct htc_hdr *)d;
	const uint8_t *p = d + sizeof(*h);
	if (len < sizeof(*h)) {
		return;
	}
	uint32_t plen = MIN((uint32_t)h->len, len - (uint32_t)sizeof(*h));
	if ((h->flags & HTC_FLAG_TRAILER) != 0 && h->trailer <= plen) {
		const uint8_t *t = p + plen - h->trailer;   /* records {id, len, data}; id 1 = credits */
		for (uint32_t o = 0; o + 2 <= h->trailer && o + 2 + t[o + 1] <= h->trailer; o += 2 + t[o + 1]) {
			if (t[o] == 1) {
				for (uint32_t i = 0; i + 1 < t[o + 1]; i += 2) {
					if (t[o + 2 + i] < EP_MAX) {
						ep[t[o + 2 + i]].credits = (uint8_t)(ep[t[o + 2 + i]].credits + t[o + 3 + i]);
					}
				}
			}
		}
		plen -= h->trailer;
		wmiq_pump();
	}
	if (h->eid < EP_MAX) {
		ep[h->eid].rx++;
	}
	if (h->eid == 0) {
		uint16_t msg = 0;
		if (plen >= 2) {
			memcpy(&msg, p, 2);
		}
		if (msg == HTC_MSG_READY && plen >= 8) {
			uint16_t cc, cs;
			memcpy(&cc, p + 2, 2);
			memcpy(&cs, p + 4, 2);
			htc_ready = true;
			ep[0].svc = SVC_RSVD_CTRL;
			ep[0].ul = 0;
			ep[0].dl = 2;
			ep[0].up = true;
			LOG("t=%u ms: *** HTC READY: credits %u x %u, %u endpoints ***", g_ms, cc, cs, p[6]);
			htc_connect(SVC_HTT_DATA);          /* ath10k_core_start: htt, then wmi */
		} else if (msg == HTC_MSG_CONNECT_RESP && plen >= 8) {
			uint16_t svc, max;
			memcpy(&svc, p + 2, 2);
			memcpy(&max, p + 6, 2);
			uint8_t status = p[4], eid = p[5];
			LOG("t=%u ms: htc: connect resp svc %x status %u eid %u max_msg %u", g_ms, svc, status, eid, max);
			if (status != 0 || eid >= EP_MAX) {
				return;
			}
			ep[eid].svc = svc;
			ep[eid].max_msg = max;
			ep[eid].ul = svc == SVC_WMI_CONTROL ? 3 : 4;
			ep[eid].dl = svc == SVC_WMI_CONTROL ? 2 : 1;
			ep[eid].up = true;
			ep[eid].credit_flow = svc == SVC_WMI_CONTROL;
			ep[eid].credits = ep[eid].credit_flow ? 1 : 0;
			if (svc == SVC_HTT_DATA) {
				htt_eid = eid;
				htc_connect(SVC_WMI_CONTROL);
			} else if (svc == SVC_WMI_CONTROL) {
				wmi_eid = eid;
				uint8_t m[12] = { 0 };
				uint16_t id = HTC_MSG_SETUP_COMPLETE_EX;
				memcpy(m, &id, 2);
				htc_setup = htc_send(0, m, sizeof(m));
				LOG("t=%u ms: htc: SETUP_COMPLETE_EX %s", g_ms, htc_setup ? "sent" : "FAILED");
			}
		}
	} else if (h->eid == wmi_eid) {
		wmi_rx(p, plen);
	} else if (h->eid == htt_eid) {
		htt_rx(p, plen);
	}
}

/* ---------------- WMI (TLV, ath10k wmi-tlv.c) and the passive scan */

#define WMI_EV_SERVICE_READY 0x1
#define WMI_EV_READY        0x2
#define WMI_EV_SERVICE_AVAILABLE 0x3
#define WMI_EV_SCAN         0x3001
#define WMI_EV_MGMT_RX      0x7001
#define WMI_CMD_INIT        0x1
#define CMD_START_SCAN      0x3001
#define CMD_SCAN_CHAN_LIST  0x3003
#define CMD_VDEV_CREATE     0x5001
#define TAG_ARRAY_UINT32    0x10
#define TAG_ARRAY_BYTE      0x11
#define TAG_ARRAY_STRUCT    0x12
#define TAG_ARRAY_FIXED_STRUCT 0x13
#define TAG_SERVICE_READY   0x20
#define TAG_HOST_MEM_REQ    0x22
#define TAG_READY_EVENT     0x23
#define TAG_SCAN_EVENT      0x24
#define TAG_MGMT_RX_HDR     0x2C
#define TAG_INIT_CMD        0x4A
#define TAG_RESOURCE_CONFIG 0x4B
#define TAG_HOST_MEM_CHUNK  0x4C
#define TAG_START_SCAN_CMD  0x4D
#define TAG_SCAN_CHAN_LIST_CMD 0x4F
#define TAG_CHANNEL         0x50
#define TAG_VDEV_CREATE_CMD 0x56
#define TAG_SERVICE_AVAILABLE 0x22F
#define ABI_VER0            0x01000000u
#define ABI_VER1            53
#define ABI_NS0             0x5F414351u         /* "QCA_" */
#define ABI_NS1             0x00004C4Du         /* "ML" */
#define SVC_RX_FULL_REORDER 65
#define SVC_EXTEND_ADDRESS  179
#define NUM_PEERS           33
#define NUM_VDEVS           4
#define MAX_MEM_REQS        8
#define MAX_MEM_TOTAL       (4u << 20)

struct wmi_mem_req { uint32_t req_id, unit_size, num_unit_info, num_units; };
static uint32_t wmi_svc_map[32], wmi_svc_ext[4], wmi_nreq;
static struct wmi_mem_req wmi_req[MAX_MEM_REQS];
static uint64_t wmi_chunk_pa[MAX_MEM_REQS];
static uint32_t wmi_chunk_len[MAX_MEM_REQS];
static bool wmi_init_sent, wmi_ready, wmi_seen_bmap, wmi_seen_reqs;
static uint8_t wmi_mac[6];

static bool
wmi_svc(uint32_t bit)
{
	if (bit < 128) {
		return (wmi_svc_map[bit / 4] & (1u << (bit % 4))) != 0;
	}
	bit -= 128;
	return bit < 128 && (wmi_svc_ext[bit / 32] & (1u << (bit % 32))) != 0;
}

static uint8_t *
wmi_put_tlv(uint8_t *p, uint16_t tag, uint32_t len)
{
	uint16_t l = (uint16_t)len;
	memcpy(p, &l, 2);
	memcpy(p + 2, &tag, 2);
	return p + 4;
}

static uint8_t *
put32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, 4);
	return p + 4;
}

static bool
wmi_send(uint32_t cmd, const void *tlvs, uint32_t len)
{
	static uint8_t m[2048];
	if (len + 4 > sizeof(m)) {
		return false;
	}
	put32(m, cmd & 0xFFFFFF);
	memcpy(m + 4, tlvs, len);
	return htc_wmi_send(m, len + 4);
}

/* walk the TLVs of SERVICE_READY (ath10k_wmi_tlv_svc_rdy_parse) */
static void
wmi_svc_ready(const uint8_t *p, uint32_t len)
{
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, p + o, 2);
		memcpy(&tag, p + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		const uint8_t *v = p + o + 4;
		if (tag == TAG_SERVICE_READY && l >= 16) {
			uint32_t fw, a0, rf;
			memcpy(&fw, v, 4);
			memcpy(&a0, v + 4, 4);
			memcpy(&rf, v + 4 + 24 + 8, 4);
			LOG("wmi: fw %08x abi %08x rf_chains %u", fw, a0, rf);
		} else if (tag == TAG_ARRAY_UINT32 && !wmi_seen_bmap) {
			wmi_seen_bmap = true;
			memcpy(wmi_svc_map, v, MIN((uint32_t)l, (uint32_t)sizeof(wmi_svc_map)));
		} else if (tag == TAG_ARRAY_STRUCT && !wmi_seen_reqs) {
			wmi_seen_reqs = true;
			for (uint32_t q = 0; q + 4 <= l;) {
				uint16_t ql, qt;
				memcpy(&ql, v + q, 2);
				memcpy(&qt, v + q + 2, 2);
				if (q + 4 + ql > l) {
					break;
				}
				if (qt == TAG_HOST_MEM_REQ && ql >= sizeof(struct wmi_mem_req) && wmi_nreq < MAX_MEM_REQS) {
					memcpy(&wmi_req[wmi_nreq], v + q + 4, sizeof(struct wmi_mem_req));
					LOG("wmi: mem_req %u: id %u unit %u info %x units %u", wmi_nreq, wmi_req[wmi_nreq].req_id,
					    wmi_req[wmi_nreq].unit_size, wmi_req[wmi_nreq].num_unit_info, wmi_req[wmi_nreq].num_units);
					wmi_nreq++;
				}
				q += 4 + ql;
			}
		}
		o += 4 + l;
	}
}

static void
wmi_send_init(void)
{
	static uint8_t m[1024];
	uint8_t *p = m;
	uint32_t total = 0, n = wmi_nreq;
	uint64_t pa = 0;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t units = wmi_req[i].num_units;
		if (wmi_req[i].num_unit_info & 6) {
			units = NUM_PEERS + 1;
		} else if (wmi_req[i].num_unit_info & 1) {
			units = NUM_VDEVS + 1;
		}
		wmi_chunk_len[i] = units * ((wmi_req[i].unit_size + 3) & ~3u);
		total += (wmi_chunk_len[i] + 0xfff) & ~0xfffu;
	}
	if (total != 0 && (total > MAX_MEM_TOTAL || pool_alloc(total, &pa) == NULL)) {
		LOG("wmi: host memory %u bytes not given", total);
		n = 0;
	}
	for (uint32_t i = 0, off = 0; i < n; i++) {
		wmi_chunk_pa[i] = pa + off;
		off += (wmi_chunk_len[i] + 0xfff) & ~0xfffu;
	}
	bzero(m, sizeof(m));
	p = wmi_put_tlv(p, TAG_INIT_CMD, 24 + 4);
	p = put32(p, ABI_VER0);
	p = put32(p, ABI_VER1);
	p = put32(p, ABI_NS0);
	p = put32(p, ABI_NS1);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put32(p, n);
	/* wmi_tlv_resource_config, 44 x u32, ath10k values for wcn3990 */
	uint32_t rc[44] = { 0 };
	rc[0] = NUM_VDEVS;
	rc[1] = NUM_PEERS;
	if (wmi_svc(SVC_RX_FULL_REORDER)) {
		rc[2] = NUM_VDEVS;
		rc[3] = NUM_VDEVS;
	}
	rc[4] = 2;                                  /* peer keys */
	rc[5] = NUM_PEERS * 2;                      /* tids */
	rc[6] = 16;                                 /* ast skid limit */
	rc[7] = 0x7;                                /* tx chain mask */
	rc[8] = 0x7;                                /* rx chain mask */
	rc[9] = 0x64; rc[10] = 0x64; rc[11] = 0x64; rc[12] = 0x28;
	rc[13] = 1;                                 /* rx decap: native wifi */
	rc[14] = 4;                                 /* scan max pending */
	rc[15] = NUM_VDEVS;                         /* bmiss offload */
	rc[16] = NUM_VDEVS;                         /* roam offload */
	rc[17] = 8;                                 /* roam ap profiles */
	rc[21] = 0x400;                             /* tx dbglog size */
	rc[22] = 2;                                 /* wds entries */
	rc[27] = 2;                                 /* gtk offload */
	rc[28] = 1024 + 32;                         /* msdu descs */
	rc[29] = 2;                                 /* frag entries */
	rc[30] = 1;                                 /* tdls vdevs */
	rc[31] = 0x20;                              /* tdls conn table */
	rc[32] = 2;                                 /* beacon tx offload */
	rc[33] = 5;                                 /* mcast filter entries */
	rc[34] = 22;                                /* wow filters */
	rc[35] = 6;                                 /* keepalive patterns */
	rc[37] = 1;
	rc[38] = 1;
	rc[43] = 1u << 9;                           /* MGMT_BUNDLE_TX_COMPL */
	p = wmi_put_tlv(p, TAG_RESOURCE_CONFIG, sizeof(rc));
	memcpy(p, rc, sizeof(rc));
	p += sizeof(rc);
	p = wmi_put_tlv(p, TAG_ARRAY_STRUCT, n * 20);
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *c = wmi_put_tlv(p, TAG_HOST_MEM_CHUNK, 16);
		c = put32(c, wmi_req[i].req_id);
		c = put32(c, (uint32_t)wmi_chunk_pa[i]);
		c = put32(c, wmi_chunk_len[i]);
		put32(c, wmi_svc(SVC_EXTEND_ADDRESS) ? (uint32_t)(wmi_chunk_pa[i] >> 32) : 0);
		p += 20;
	}
	wmi_init_sent = wmi_send(WMI_CMD_INIT, m, (uint32_t)(p - m));
	LOG("t=%u ms: wmi: INIT (%u chunks, %u bytes host memory) %s", g_ms, n, total, wmi_init_sent ? "sent" : "FAILED");
}

/* scan: 2.4 GHz 1-13, 5 GHz UNII-1/2/2e/3 */
static const uint16_t scan_freqs[] = {
	2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
	5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
	5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
	5745, 5765, 5785, 5805, 5825,
};
#define NFREQ ((uint32_t)(sizeof(scan_freqs) / sizeof(scan_freqs[0])))
static uint8_t our_mac[6] = { 0x02, 0x4C, 0x41, 0x56, 0x37, 0x53 };         /* fallback: LAV7S */
struct bss {
	uint8_t bssid[6]; char ssid[33]; uint8_t chan; int8_t rssi; uint16_t seen;
	uint8_t raw_ssid[32], raw_ssid_len; uint16_t freq, bintval, capab, ie_len; uint32_t last_ms; uint8_t ie[768];
};
static struct bss bss[64];
static uint32_t nbss, scans, scan_frames;
static volatile uint32_t api_scans_done;
static bool scan_started, scanning;
static unsigned next_scan_ms;

static bool
scan_send_start(void)
{
	static uint8_t m[512];
	uint8_t *p = m, *c;
	bzero(m, sizeof(m));
	c = wmi_put_tlv(p, TAG_START_SCAN_CMD, 100);
	c = put32(c, 0xA000 | (scans + 1));         /* scan_id */
	c = put32(c, 0xA000 | 1);                   /* scan_req_id */
	c = put32(c, 0);                            /* vdev */
	c = put32(c, 1);                            /* priority low */
	c = put32(c, 0x001 | 0x002 | 0x004 | 0x008 | 0x100 | 0x010);   /* events */
	c = put32(c, 50);                           /* dwell active */
	c = put32(c, 150);                          /* dwell passive */
	c = put32(c, 50);                           /* min rest */
	c = put32(c, 500);                          /* max rest */
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 20000);                        /* max scan time */
	c = put32(c, 5);                            /* probe delay */
	bool targeted = api_scan_ssid_len > 0 && api_scan_ssid_len <= 32;
	c = put32(c, targeted ? (0x10 ^ 0x20) : ((0x01 | 0x10) ^ 0x20));
	c = put32(c, 0);
	c = put32(c, NFREQ);
	c = put32(c, 1);                            /* bssids */
	c = put32(c, targeted ? 1u : 0u);           /* ssids */
	c = put32(c, 0);                            /* ie_len */
	c = put32(c, 3);                            /* num_probes */
	p = c + 16;                                 /* mac addr + mask: zero */
	c = wmi_put_tlv(p, TAG_ARRAY_UINT32, NFREQ * 4);
	for (uint32_t i = 0; i < NFREQ; i++) {
		c = put32(c, scan_freqs[i]);
	}
	if (targeted) {
		uint8_t *s = wmi_put_tlv(c, TAG_ARRAY_FIXED_STRUCT, 36);
		s = put32(s, api_scan_ssid_len);
		memcpy(s, api_scan_ssid, api_scan_ssid_len);
		p = s + 32;
	} else {
		p = wmi_put_tlv(c, TAG_ARRAY_FIXED_STRUCT, 0);
	}
	c = wmi_put_tlv(p, TAG_ARRAY_FIXED_STRUCT, 8);  /* bssid: broadcast */
	memset(c, 0xFF, 6);
	p = wmi_put_tlv(c + 8, TAG_ARRAY_BYTE, 0);
	return wmi_send(CMD_START_SCAN, m, (uint32_t)(p - m));
}

static void
scan_start(void)
{
	static uint8_t m[1536];
	uint8_t *p = m, *c;

	if (scan_started) {
		return;
	}
	scan_started = true;
	/* channel list, every channel passive: nothing is transmitted */
	p = put32(wmi_put_tlv(p, TAG_SCAN_CHAN_LIST_CMD, 4), NFREQ);
	p = wmi_put_tlv(p, TAG_ARRAY_STRUCT, NFREQ * (4 + 24));
	for (uint32_t i = 0; i < NFREQ; i++) {
		uint32_t mode = scan_freqs[i] < 4000 ? 1 : 0;
		uint32_t flags = mode | (1u << 7) | (1u << 11) | (scan_freqs[i] < 4000 ? 0 : (1u << 12));
		c = wmi_put_tlv(p, TAG_CHANNEL, 24);
		c = put32(c, scan_freqs[i]);
		c = put32(c, scan_freqs[i]);
		c = put32(c, 0);
		c = put32(c, flags);
		c = put32(c, (40u << 8) | (40u << 16));
		p = put32(c, 40u << 8);
	}
	bool a = wmi_send(CMD_SCAN_CHAN_LIST, m, (uint32_t)(p - m));
	uint8_t v[4 + 20] = { 0 };
	c = wmi_put_tlv(v, TAG_VDEV_CREATE_CMD, 20);
	c = put32(c, 0);                            /* vdev 0 */
	c = put32(c, 2);                            /* station */
	c = put32(c, 0);
	memcpy(c, our_mac, 6);
	bool b = wmi_send(CMD_VDEV_CREATE, v, sizeof(v));
	scanning = scan_send_start();
	LOG("t=%u ms: scan: chan list (%u ch) %s, vdev %s, passive scan %s", g_ms, NFREQ, a ? "ok" : "FAILED",
	    b ? "ok" : "FAILED", scanning ? "requested" : "FAILED");
}

/* ---------------- HTT setup (ath10k htt.c ath10k_htt_setup, 64-bit, WCN3990), after WMI READY */

/*
 * Without the host rx ring the radio receives (pdev rx_frame grows) but no frame reaches the
 * firmware's rx path: no beacon, no scan result (topaz-woa v0.12). So, before the scan:
 * VERSION_REQ -> VERSION_CONF (or 2 s), FRAG_DESC_BANK_CFG, RX_RING_CFG (host ring of buffer
 * addresses + host-written alloc index), AGGR_CFG v2. All on the HTT endpoint (CE4).
 */
#define H2T_VERSION_REQ     0
#define H2T_RX_RING_CFG     2
#define H2T_AGGR_CFG        5
#define H2T_FRAG_DESC_BANK_CFG 6
#define T2H_VERSION_CONF    0x00
#define T2H_RX_IN_ORD_PADDR_IND 0x12
#define HTT_RING_SIZE       256
#define HTT_BUF_SIZE        2048
#define HTT_MAX_PENDING_TX  (1024 + 32)
#define HTT_EXT_DESC_SIZE   72
/* wcn3990 htt_rx_desc_v2 offsets in 4-byte words */
#define OFF_ATTENTION       1
#define OFF_FRAG_INFO       2
#define OFF_MPDU_START      4
#define OFF_MSDU_START      7
#define OFF_MSDU_END        12
#define OFF_MPDU_END        26
#define OFF_PPDU_START      27
#define OFF_PPDU_END        37
#define OFF_HDR_STATUS      74
#define OFF_MSDU_PAYLOAD    90

static uint8_t *htt_blk, *htt_bank, *htt_buf;
static uint64_t htt_ring_pa, htt_idx_pa, htt_bank_pa, htt_buf_pa;
static volatile uint64_t *htt_ring;
static volatile uint32_t *htt_idx;
static uint32_t htt_alloc, htt_state, htt_msgs, htt_msdus, htt_req_ms;

static bool htt_send(const void *d, uint32_t len) { return htt_eid != 0xFF && htc_send(htt_eid, d, len); }

static void
htt_post(uint64_t pa)
{
	*(volatile uint32_t *)(htt_buf + (pa - htt_buf_pa) + 4 * OFF_ATTENTION) = 0;
	htt_ring[htt_alloc] = pa;
	htt_alloc = (htt_alloc + 1) & (HTT_RING_SIZE - 1);
}

static void
htt_publish(void)
{
	mb();                                       /* ring entries before the index */
	*htt_idx = htt_alloc;
	mb();
}

static uint8_t *put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); return p + 2; }
static uint8_t *put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); return p + 8; }

static void
htt_configure(const char *why)
{
	uint8_t m[64] = { 0 }, *p = m;

	htt_state = 2;
	/* ath10k_htt_send_frag_desc_bank_cfg_64 */
	*p++ = H2T_FRAG_DESC_BANK_CFG;
	*p++ = 0;
	*p++ = 1;                                   /* num_banks */
	*p++ = HTT_EXT_DESC_SIZE;
	p = put64(p, htt_bank_pa);
	p += 3 * 8;
	p = put16(p, 0);
	p = put16(p, HTT_MAX_PENDING_TX - 1);
	p += 3 * 4;
	p += 4 + 2 + 2;
	*p++ = 1;
	*p++ = 0;
	bool a = htt_send(m, sizeof(m));
	/* ath10k_htt_send_rx_ring_cfg_64 */
	for (uint32_t i = 0; i < HTT_RING_SIZE - 1; i++) {
		htt_post(htt_buf_pa + (uint64_t)i * HTT_BUF_SIZE);
	}
	uint8_t r[48] = { 0 };
	p = r;
	*p++ = H2T_RX_RING_CFG;
	*p++ = 1;
	p = put16(p, 0);
	p = put64(p, htt_idx_pa);
	p = put64(p, htt_ring_pa);
	p = put16(p, HTT_RING_SIZE);
	p = put16(p, HTT_BUF_SIZE);
	p = put16(p, 0xFFFF);                       /* every frame type, management included */
	p = put16(p, 0);                            /* fw_idx_init_val */
	p = put16(p, OFF_HDR_STATUS);
	p = put16(p, OFF_MSDU_PAYLOAD);
	p = put16(p, OFF_PPDU_START);
	p = put16(p, OFF_PPDU_END);
	p = put16(p, OFF_MPDU_START);
	p = put16(p, OFF_MPDU_END);
	p = put16(p, OFF_MSDU_START);
	p = put16(p, OFF_MSDU_END);
	p = put16(p, OFF_ATTENTION);
	p = put16(p, OFF_FRAG_INFO);
	htt_publish();
	bool b = htt_send(r, sizeof(r));
	uint8_t g[4] = { H2T_AGGR_CFG, 64, 3, 0 };
	bool c = htt_send(g, sizeof(g));
	LOG("t=%u ms: htt (%s): frag bank %s, rx ring cfg %s (%u bufs), aggr cfg %s", g_ms, why, a ? "ok" : "FAILED",
	    b ? "ok" : "FAILED", HTT_RING_SIZE - 1, c ? "ok" : "FAILED");
	scan_start();
}

static void
htt_start(void)
{
	uint64_t pa = 0;
	uint32_t ring = (HTT_RING_SIZE * 8 + 64 + 0xfff) & ~0xfffu;
	uint32_t bank = (HTT_MAX_PENDING_TX * HTT_EXT_DESC_SIZE + 0xfff) & ~0xfffu;

	if (htt_state != 0) {
		return;
	}
	htt_blk = (uint8_t *)pool_alloc(ring + bank + HTT_RING_SIZE * HTT_BUF_SIZE, &pa);
	if (htt_blk == NULL) {
		LOG("htt: no memory, scanning without it");
		scan_start();
		return;
	}
	htt_ring = (volatile uint64_t *)htt_blk;
	htt_ring_pa = pa;
	htt_idx = (volatile uint32_t *)(htt_blk + HTT_RING_SIZE * 8);
	htt_idx_pa = pa + HTT_RING_SIZE * 8;
	htt_bank = htt_blk + ring;
	htt_bank_pa = pa + ring;
	htt_buf = htt_blk + ring + bank;
	htt_buf_pa = pa + ring + bank;
	htt_state = 1;
	htt_req_ms = g_ms;
	uint8_t m[4] = { H2T_VERSION_REQ, 0, 0, 0 };
	LOG("t=%u ms: htt: VERSION_REQ %s", g_ms, htt_send(m, sizeof(m)) ? "sent" : "FAILED");
}

static void
htt_rx(const uint8_t *p, uint32_t len)
{
	uint8_t type = len != 0 ? p[0] : 0xFF;
	htt_msgs++;
	if (type == T2H_VERSION_CONF && len >= 3) {
		LOG("t=%u ms: *** HTT VERSION_CONF %u.%u ***", g_ms, p[2], p[1]);
		if (htt_state == 1) {
			htt_configure("version conf");
		}
		return;
	}
	if (type == 0x07 && len >= 4) {            /* TX_COMPL_IND */
		htt_tx_compl(p, len);
		return;
	}
	if (type == T2H_RX_IN_ORD_PADDR_IND && len >= 8) {
		uint16_t n;
		memcpy(&n, p + 6, 2);
		const uint8_t *d = p + 8;
		for (uint32_t i = 0; i < n && 8 + (i + 1) * 12 <= len; i++, d += 12) {
			uint64_t pa;
			memcpy(&pa, d, 8);
			if (pa < htt_buf_pa || pa >= htt_buf_pa + (uint64_t)HTT_RING_SIZE * HTT_BUF_SIZE ||
			    ((pa - htt_buf_pa) % HTT_BUF_SIZE) != 0) {
				continue;
			}
			htt_msdus++;
			uint16_t mlen;
			memcpy(&mlen, d + 8, 2);
			if (mlen <= HTT_BUF_SIZE - 4 * OFF_MSDU_PAYLOAD) {
				w_rx_native(htt_buf + (pa - htt_buf_pa) + 4 * OFF_MSDU_PAYLOAD, mlen);
			}
			htt_post(pa);                       /* recycle the same buffer */
		}
		htt_publish();
	}
}

static void
htt_poll(void)
{
	if (htt_state == 1 && g_ms - htt_req_ms > 2000) {
		LOG("t=%u ms: htt: no VERSION_CONF in 2 s, configuring anyway", g_ms);
		htt_configure("timeout");
	}
}

static void
scan_event(const uint8_t *t, uint32_t len)
{
	uint16_t tag;
	uint32_t e[6];
	if (len < 4 + 24) {
		return;
	}
	memcpy(&tag, t + 2, 2);
	if (tag != TAG_SCAN_EVENT) {
		return;
	}
	memcpy(e, t + 4, sizeof(e));
	if (e[0] == 0x008 || e[0] == 0x100 || e[0] == 0x004) {
		return;                                 /* foreign channel / exit / bss channel */
	}
	if (e[0] == 0x001) {
		LOG("t=%u ms: scan: STARTED", g_ms);
	}
	if (e[0] == 0x002 || e[0] == 0x040 || e[0] == 0x010) {
		scanning = false;
		scans++;
		LOG("t=%u ms: *** scan %u done (event %x): %u networks, %u beacons/probe responses, %u htt msdus ***", g_ms, scans, e[0], nbss, scan_frames, htt_msdus);
		next_scan_ms = scans < 3 ? g_ms + 10000 : 0;
		api_scans_done++;
	}
}

static void
scan_mgmt_rx(const uint8_t *t, uint32_t len)
{
	uint32_t hdr[6];
	const uint8_t *f = NULL;
	uint32_t flen = 0;
	bool have_hdr = false;

	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == TAG_MGMT_RX_HDR && l >= 24 && !have_hdr) {
			memcpy(hdr, t + o + 4, sizeof(hdr));
			have_hdr = true;
		} else if (tag == TAG_ARRAY_BYTE && f == NULL) {
			f = t + o + 4;
			flen = l;
		}
		o += 4 + l;
	}
	if (!have_hdr || f == NULL) {
		return;
	}
	flen = MIN(hdr[4], flen);
	if (flen >= 24 && (f[0] & 0x0C) == 0 && (f[0] >> 4) != 8 && (f[0] >> 4) != 5) {
		w_assoc_mgmt_rx(f, flen);               /* auth, assoc response, deauth, disassoc */
		return;
	}
	if (flen < 36 || (f[0] & 0x0C) != 0 || ((f[0] >> 4) != 8 && (f[0] >> 4) != 5)) {
		return;                                 /* beacons and probe responses only */
	}
	scan_frames++;
	int32_t rssi = (int32_t)hdr[1] - 95;
	uint32_t chan = hdr[0];
	char ssid[33] = "";
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 0) {
			uint32_t n = MIN((uint32_t)f[o + 1], 32u);
			for (uint32_t i = 0; i < n; i++) {
				uint8_t ch = f[o + 2 + i];
				ssid[i] = (ch >= 0x20 && ch != 0x7F) ? (char)ch : '?';
			}
			ssid[n] = 0;
			if (n == 0 || f[o + 2] == 0) {
				strlcpy(ssid, "<hidden>", sizeof(ssid));
			}
		} else if (f[o] == 3 && f[o + 1] == 1) {
			chan = f[o + 2];
		}
	}
	struct bss *b = NULL;
	bool fresh = false;
	for (uint32_t i = 0; i < nbss; i++) {
		if (memcmp(bss[i].bssid, f + 16, 6) == 0) {
			b = &bss[i];
			break;
		}
	}
	if (b == NULL) {
		if (nbss >= 64) {
			return;
		}
		b = &bss[nbss++];
		bzero(b, sizeof(*b));
		memcpy(b->bssid, f + 16, 6);
		fresh = true;
	}
	b->seen++;
	b->rssi = (int8_t)rssi;
	b->chan = (uint8_t)chan;
	b->freq = (uint16_t)(chan == 14 ? 2484 : chan < 14 ? 2407 + 5 * chan : 5000 + 5 * chan);
	b->last_ms = g_ms;
	memcpy(&b->bintval, f + 32, 2);
	memcpy(&b->capab, f + 34, 2);
	b->ie_len = (uint16_t)MIN(flen - 36, (uint32_t)sizeof(b->ie));
	memcpy(b->ie, f + 36, b->ie_len);
	strlcpy(b->ssid, ssid, sizeof(b->ssid));
	b->raw_ssid_len = 0;
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 0) {
			b->raw_ssid_len = (uint8_t)MIN((uint32_t)f[o + 1], 32u);
			memcpy(b->raw_ssid, f + o + 2, b->raw_ssid_len);
			break;
		}
	}
	if (!fresh) {
		return;
	}
	LOG("t=%u ms: net %2u: %02x:%02x:%02x:**:**:** ch %3u %4d dBm '%s'", g_ms, nbss, b->bssid[0], b->bssid[1],
	    b->bssid[2], b->chan, b->rssi, b->ssid);
}

/* ---------------- the radio for the rest of the kernel (sys-independent C API) */

/*
 * What another part of the kernel may ask of the radio once it is up: a scan, and what the
 * scans heard (each access point with its beacon's information elements, from which a reader
 * tells the network's protection). The modem thread does the work; a caller's scan waits.
 */
struct lav_wlan_bss {
	uint8_t bssid[6];
	uint8_t ssid[32], ssid_length;
	uint16_t frequency;                         /* MHz */
	int16_t rssi;                               /* dBm */
	uint16_t beacon_interval, capability;
	uint32_t age_ms;
	uint16_t elements_length;
	uint8_t elements[768];
};
void (*lav_wlan_ready_hook)(void);
bool lav_wlan_ready(void);
int lav_wlan_scan(void);
bool lav_wlan_heard(unsigned index, struct lav_wlan_bss *bss);
void lav_wlan_address(uint8_t address[6]);

static volatile bool api_scan_asked;
static bool api_ready;

bool
lav_wlan_ready(void)
{
	return api_ready;
}

void
lav_wlan_address(uint8_t address[6])
{
	memcpy(address, our_mac, 6);
}

int
lav_wlan_scan(void)
{
	if (!api_ready) {
		return ENXIO;
	}
	uint32_t before = api_scans_done;
	api_scan_asked = true;
	for (int i = 0; i < 300 && api_scans_done == before; i++) {   /* 30 s */
		wlan_wait(100);
	}
	return api_scans_done != before ? 0 : ETIMEDOUT;
}

bool
lav_wlan_heard(unsigned index, struct lav_wlan_bss *out)
{
	if (index >= nbss) {
		return false;
	}
	const struct bss *b = &bss[index];
	bzero(out, sizeof(*out));
	memcpy(out->bssid, b->bssid, 6);
	memcpy(out->ssid, b->raw_ssid, b->raw_ssid_len);
	out->ssid_length = b->raw_ssid_len;
	out->frequency = b->freq;
	out->rssi = b->rssi;
	out->beacon_interval = b->bintval;
	out->capability = b->capab;
	out->age_ms = g_ms - b->last_ms;
	out->elements_length = MIN(b->ie_len, (uint16_t)sizeof(out->elements));
	memcpy(out->elements, b->ie, out->elements_length);
	return true;
}

/* ---------------- WPA2-PSK crypto, self-contained (SHA-1, HMAC, PBKDF2, PRF, AES-128 unwrap) */

/*
 * The handshake is done here, in the kernel: wifid hands over the passphrase as typed. Small and
 * self-contained on purpose: libkern's SHA-1/AES go through corecrypto, which this kernel may not
 * have registered.
 */
struct w_sha1 { uint32_t h[5]; uint64_t n; uint8_t b[64]; uint32_t bl; };

static inline uint32_t rol32(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }

static void
w_sha1_block(struct w_sha1 *c, const uint8_t *p)
{
	uint32_t w[80], a = c->h[0], b = c->h[1], d = c->h[2], e = c->h[3], f = c->h[4];
	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (int i = 16; i < 80; i++) {
		w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}
	for (int i = 0; i < 80; i++) {
		uint32_t k, x;
		if (i < 20) {
			x = (b & d) | (~b & e); k = 0x5A827999;
		} else if (i < 40) {
			x = b ^ d ^ e; k = 0x6ED9EBA1;
		} else if (i < 60) {
			x = (b & d) | (b & e) | (d & e); k = 0x8F1BBCDC;
		} else {
			x = b ^ d ^ e; k = 0xCA62C1D6;
		}
		uint32_t t = rol32(a, 5) + x + f + k + w[i];
		f = e; e = d; d = rol32(b, 30); b = a; a = t;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += d; c->h[3] += e; c->h[4] += f;
}

static void
w_sha1_init(struct w_sha1 *c)
{
	c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE; c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0;
	c->n = 0;
	c->bl = 0;
}

static void
w_sha1_update(struct w_sha1 *c, const uint8_t *p, size_t len)
{
	c->n += len;
	while (len > 0) {
		uint32_t take = (uint32_t)MIN((size_t)(64 - c->bl), len);
		memcpy(c->b + c->bl, p, take);
		c->bl += take;
		p += take;
		len -= take;
		if (c->bl == 64) {
			w_sha1_block(c, c->b);
			c->bl = 0;
		}
	}
}

static void
w_sha1_final(struct w_sha1 *c, uint8_t out[20])
{
	uint64_t bits = c->n * 8;
	uint8_t pad = 0x80, z = 0;
	w_sha1_update(c, &pad, 1);
	while (c->bl != 56) {
		w_sha1_update(c, &z, 1);
	}
	uint8_t l[8];
	for (int i = 0; i < 8; i++) {
		l[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	w_sha1_update(c, l, 8);
	for (int i = 0; i < 5; i++) {
		out[4 * i] = (uint8_t)(c->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->h[i];
	}
}

/* HMAC-SHA1 over up to three pieces */
static void
w_hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *a, size_t al, const uint8_t *b, size_t bl,
    const uint8_t *c3, size_t cl, uint8_t out[20])
{
	uint8_t k[64] = { 0 }, ipad[64], opad[64], inner[20];
	struct w_sha1 s;
	if (klen > 64) {
		w_sha1_init(&s);
		w_sha1_update(&s, key, klen);
		w_sha1_final(&s, k);
	} else {
		memcpy(k, key, klen);
	}
	for (int i = 0; i < 64; i++) {
		ipad[i] = k[i] ^ 0x36;
		opad[i] = k[i] ^ 0x5c;
	}
	w_sha1_init(&s);
	w_sha1_update(&s, ipad, 64);
	if (al) w_sha1_update(&s, a, al);
	if (bl) w_sha1_update(&s, b, bl);
	if (cl) w_sha1_update(&s, c3, cl);
	w_sha1_final(&s, inner);
	w_sha1_init(&s);
	w_sha1_update(&s, opad, 64);
	w_sha1_update(&s, inner, 20);
	w_sha1_final(&s, out);
}

/* PMK = PBKDF2-HMAC-SHA1(passphrase, ssid, 4096, 32) */
static void
w_pbkdf2_pmk(const uint8_t *pass, size_t plen, const uint8_t *ssid, size_t slen, uint8_t pmk[32])
{
	for (uint32_t blk = 1; blk <= 2; blk++) {
		uint8_t cnt[4] = { (uint8_t)(blk >> 24), (uint8_t)(blk >> 16), (uint8_t)(blk >> 8), (uint8_t)blk };
		uint8_t u[20], t[20];
		w_hmac_sha1(pass, plen, ssid, slen, cnt, 4, NULL, 0, u);
		memcpy(t, u, 20);
		for (int i = 1; i < 4096; i++) {
			w_hmac_sha1(pass, plen, u, 20, NULL, 0, NULL, 0, u);
			for (int j = 0; j < 20; j++) {
				t[j] ^= u[j];
			}
		}
		memcpy(pmk + 20 * (blk - 1), t, blk == 1 ? 20 : 12);
	}
}

/* IEEE 802.11 PRF-SHA1 */
static void
w_prf(const uint8_t *key, size_t klen, const char *label, const uint8_t *data, size_t dlen, uint8_t *out, size_t olen)
{
	uint8_t buf[128], h[20];
	size_t ll = strlen(label);
	for (uint8_t i = 0; olen > 0; i++) {
		memcpy(buf, label, ll);
		buf[ll] = 0;
		memcpy(buf + ll + 1, data, dlen);
		buf[ll + 1 + dlen] = i;
		w_hmac_sha1(key, klen, buf, ll + 2 + dlen, NULL, 0, NULL, 0, h);
		size_t take = MIN(olen, (size_t)20);
		memcpy(out, h, take);
		out += take;
		olen -= take;
	}
}

/* AES-128 decryption of one block (FIPS-197), for the key unwrap of the GTK */
static const uint8_t aes_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static uint8_t aes_xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t aes_mul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = aes_xt(a); b >>= 1; } return r; }

static void
aes128_expand(const uint8_t key[16], uint8_t rk[176])
{
	uint8_t rcon = 1;
	memcpy(rk, key, 16);
	for (int i = 16; i < 176; i += 4) {
		uint8_t t[4];
		memcpy(t, rk + i - 4, 4);
		if (i % 16 == 0) {
			uint8_t x = t[0];
			t[0] = aes_sbox[t[1]] ^ rcon; t[1] = aes_sbox[t[2]]; t[2] = aes_sbox[t[3]]; t[3] = aes_sbox[x];
			rcon = aes_xt(rcon);
		}
		for (int j = 0; j < 4; j++) {
			rk[i + j] = rk[i - 16 + j] ^ t[j];
		}
	}
}

static void
aes128_decrypt(const uint8_t rk[176], uint8_t s[16])
{
	uint8_t inv[256];
	for (int i = 0; i < 256; i++) {
		inv[aes_sbox[i]] = (uint8_t)i;
	}
	for (int j = 0; j < 16; j++) {
		s[j] ^= rk[160 + j];
	}
	for (int r = 9; r >= 0; r--) {
		uint8_t t[16];
		for (int c = 0; c < 4; c++) {           /* inverse shift rows + inverse sub bytes */
			for (int row = 0; row < 4; row++) {
				t[4 * ((c + row) % 4) + row] = inv[s[4 * c + row]];
			}
		}
		for (int j = 0; j < 16; j++) {
			t[j] ^= rk[16 * r + j];
		}
		if (r == 0) {
			memcpy(s, t, 16);
			break;
		}
		for (int c = 0; c < 4; c++) {           /* inverse mix columns */
			uint8_t *q = t + 4 * c, a0 = q[0], a1 = q[1], a2 = q[2], a3 = q[3];
			s[4 * c] = aes_mul(a0, 14) ^ aes_mul(a1, 11) ^ aes_mul(a2, 13) ^ aes_mul(a3, 9);
			s[4 * c + 1] = aes_mul(a0, 9) ^ aes_mul(a1, 14) ^ aes_mul(a2, 11) ^ aes_mul(a3, 13);
			s[4 * c + 2] = aes_mul(a0, 13) ^ aes_mul(a1, 9) ^ aes_mul(a2, 14) ^ aes_mul(a3, 11);
			s[4 * c + 3] = aes_mul(a0, 11) ^ aes_mul(a1, 13) ^ aes_mul(a2, 9) ^ aes_mul(a3, 14);
		}
	}
}

/* RFC 3394 key unwrap with a 128-bit KEK; out gets len-8 bytes. False if the check value is wrong. */
static bool
aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t rk[176], a[8], b[16];
	size_t n = len / 8 - 1;
	if (len < 24 || len % 8 != 0) {
		return false;
	}
	aes128_expand(kek, rk);
	memcpy(a, in, 8);
	memcpy(out, in + 8, len - 8);
	for (int j = 5; j >= 0; j--) {
		for (size_t i = n; i >= 1; i--) {
			uint64_t t = (uint64_t)n * (uint64_t)j + i;
			memcpy(b, a, 8);
			for (int k = 0; k < 8; k++) {
				b[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(b + 8, out + 8 * (i - 1), 8);
			aes128_decrypt(rk, b);
			memcpy(a, b, 8);
			memcpy(out + 8 * (i - 1), b + 8, 8);
		}
	}
	for (int k = 0; k < 8; k++) {
		if (a[k] != 0xA6) {
			return false;
		}
	}
	return true;
}

static bool
w_crypto_selftest(void)
{
	static const uint8_t kek[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const uint8_t ct[24] = { 0x1F,0xA6,0x8B,0x0A,0x81,0x12,0xB4,0x47,0xAE,0xF3,0x4B,0xD8,0xFB,0x5A,0x7B,0x82,
		0x9D,0x3E,0x86,0x23,0x71,0xD2,0xCF,0xE5 };
	static const uint8_t pt[16] = { 0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF };
	static const uint8_t pmk_ref[4] = { 0xf4, 0x2c, 0x6f, 0xc5 };     /* "password"/"IEEE" (802.11 annex) */
	uint8_t out[16], pmk[32];
	bool a = aes_unwrap(kek, ct, 24, out) && memcmp(out, pt, 16) == 0;
	w_pbkdf2_pmk((const uint8_t *)"password", 8, (const uint8_t *)"IEEE", 4, pmk);
	bool b = memcmp(pmk, pmk_ref, 4) == 0;
	LOG("wpa: crypto self-test: key unwrap %s, pbkdf2 %s", a ? "ok" : "FAILED", b ? "ok" : "FAILED");
	return a && b;
}

/* ---------------- station: HTT data TX, association, WPA2-PSK, Ethernet bridge */

/*
 * Port of topaz-woa assoc.c and the TX half of htt.c, plus the 4-way handshake that Windows did
 * there: VDEV_START on the AP's channel, PEER_CREATE, open-system AUTH and ASSOC REQ as WMI
 * management frames, PEER_ASSOC + VDEV_UP, then EAPOL over the data path, keys by
 * VDEV_INSTALL_KEY. Frames to and from the rest of the kernel are Ethernet; the radio's are
 * native wifi (802.11 header without QoS + LLC/SNAP).
 */
#define CMD_VDEV_START          0x5003
#define CMD_VDEV_UP             0x5005
#define CMD_VDEV_STOP           0x5006
#define CMD_VDEV_DOWN           0x5007
#define CMD_VDEV_INSTALL_KEY    0x5009
#define CMD_PEER_CREATE         0x6001
#define CMD_PEER_DELETE         0x6002
#define CMD_PEER_SET_PARAM      0x6004
#define CMD_PEER_ASSOC          0x6005
#define CMD_MGMT_TX_SEND        0x7008
#define CMD_STA_PS_MODE         0x9001
#define TAG_VDEV_START          0x58
#define TAG_VDEV_UP             0x5c
#define TAG_VDEV_STOP           0x5d
#define TAG_VDEV_DOWN           0x5e
#define TAG_VDEV_INSTALL_KEY    0x60
#define TAG_PEER_CREATE         0x61
#define TAG_PEER_DELETE         0x62
#define TAG_PEER_SET_PARAM      0x64
#define TAG_PEER_ASSOC          0x65
#define TAG_VHT_RATE_SET        0x66
#define TAG_STA_PS_MODE         0x6c
#define TAG_MGMT_TX             0x1a6
#define PEER_FLAG_AUTH          0x1
#define PEER_FLAG_NEED_PTK_4WAY 0x4
#define PEER_PARAM_AUTHORIZE    3
#define WMI_CIPHER_TKIP         2
#define WMI_CIPHER_CCMP         4
#define FC_ASSOC_REQ            0x00
#define FC_ASSOC_RESP           0x10
#define FC_DISASSOC             0xA0
#define FC_AUTH                 0xB0
#define FC_DEAUTH               0xC0

enum sta_state { S_IDLE, S_START, S_AUTH, S_ASSOC, S_4WAY, S_UP };
static volatile enum sta_state s_state;
static volatile int s_result;                   /* of the last join: 0 joined, else an errno (EAUTH: passphrase) */
static volatile bool s_join_asked, s_leave_asked;
static volatile uint32_t s_join_done;           /* bumped when a join ends either way */
static uint8_t s_ssid[32], s_ssid_len, s_bssid[6], s_pmk[32];
static uint8_t s_body[768];                     /* the AP's beacon IEs */
static uint32_t s_body_len, s_freq, s_aid, s_tries, s_deadline, s_desc, s_msg1s;
static bool s_rsn, s_start_resp, s_ptk_set;
static int32_t s_start_status;
static uint8_t s_assoc_req[512];
static uint32_t s_assoc_req_len;
static uint8_t s_rsn_ie[22];
static uint8_t s_ptk[48], s_anonce[32], s_snonce[32], s_group_cipher;
static uint64_t s_replay;
static uint8_t *s_mgmt_va;
static uint64_t s_mgmt_pa;

void (*lav_wlan_rx_hook)(const uint8_t *frame, size_t length);
void (*lav_wlan_link_hook)(bool up);

static uint8_t *w_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); return p + 4; }
static uint8_t *w_pmac(uint8_t *p, const uint8_t *mac) { bzero(p, 8); memcpy(p, mac, 6); return p + 8; }

static uint8_t *
w_channel(uint8_t *p, uint32_t freq)
{
	uint8_t *c = wmi_put_tlv(p, TAG_CHANNEL, 24);
	c = w_p32(c, freq);
	c = w_p32(c, freq);
	c = w_p32(c, 0);
	c = w_p32(c, freq < 4000 ? 1 : 0);
	c = w_p32(c, (40u << 8) | (40u << 16));
	return w_p32(c, 40u << 8);
}

static const uint8_t *
w_find_ie(const uint8_t *ies, uint32_t len, uint8_t id)
{
	for (uint32_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2 + ies[o + 1]) {
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

/* ---- HTT data TX (ath10k_htt_tx_64, native wifi) */
#define TX_SLOTS        64
#define TX_SLOT_SIZE    2048
#define H2T_TX_FRM      1
#define TXF0_MAC_HDR    0x01
#define TXF0_NO_ENCRYPT 0x04
#define TXF0_NATIVE     (1u << 5)
#define TXF1_TID_NONQOS (16u << 6)
#define TXF1_POSTPONED  (1u << 11)
#define PREFETCH_LEN    50
#define T2H_TX_COMPL_IND 0x07

static uint8_t *tx_pool;
static uint64_t tx_pool_pa, tx_busy;
static uint32_t tx_sent, tx_done, tx_fail, tx_drop, rx_up;

static bool
htt_tx_frame(const uint8_t *f, uint32_t len, bool clear)
{
	uint8_t m[20 + 52], *p = m;
	uint32_t id, pf = (MIN(len, (uint32_t)PREFETCH_LEN) + 3) & ~3u;
	if (tx_pool == NULL) {
		tx_pool = (uint8_t *)pool_alloc(TX_SLOTS * TX_SLOT_SIZE, &tx_pool_pa);
	}
	if (tx_pool == NULL || htt_bank == NULL || htt_state != 2 || len > TX_SLOT_SIZE) {
		return false;
	}
	for (id = 0; id < TX_SLOTS && (tx_busy & (1ull << id)) != 0; id++) {
	}
	if (id == TX_SLOTS) {
		return false;
	}
	uint64_t pa = tx_pool_pa + (uint64_t)id * TX_SLOT_SIZE;
	memcpy(tx_pool + id * TX_SLOT_SIZE, f, len);
	uint8_t *ext = htt_bank + id * HTT_EXT_DESC_SIZE;  /* frags[0] at +24: paddr_lo, paddr_hi16, len16 */
	bzero(ext, HTT_EXT_DESC_SIZE);
	uint32_t lo = (uint32_t)pa;
	uint16_t hi = (uint16_t)(pa >> 32), l16 = (uint16_t)len;
	memcpy(ext + 24, &lo, 4);
	memcpy(ext + 28, &hi, 2);
	memcpy(ext + 30, &l16, 2);
	mb();
	bzero(m, sizeof(m));
	*p++ = H2T_TX_FRM;
	*p++ = (uint8_t)(TXF0_MAC_HDR | TXF0_NATIVE | (clear ? TXF0_NO_ENCRYPT : 0));
	p = put16(p, (uint16_t)(TXF1_TID_NONQOS | TXF1_POSTPONED));   /* vdev 0 */
	p = put16(p, (uint16_t)len);
	p = put16(p, (uint16_t)id);
	p = put64(p, htt_bank_pa + (uint64_t)id * HTT_EXT_DESC_SIZE);
	p = w_p32(p, 0xFFFF);                       /* peer id: invalid */
	memcpy(p, f, MIN(len, pf));
	if (!htt_send(m, 20 + pf)) {
		return false;
	}
	tx_busy |= 1ull << id;
	tx_sent++;
	return true;
}

static void
htt_tx_compl(const uint8_t *p, uint32_t len)
{
	uint32_t n = p[2], st = p[1] & 7;
	for (uint32_t i = 0; i < n && 4 + 2 * (i + 1) <= len; i++) {
		uint16_t id;
		memcpy(&id, p + 4 + 2 * i, 2);
		if (id < TX_SLOTS) {
			tx_busy &= ~(1ull << id);
		}
	}
	tx_done += n;
	if (st != 0) {
		tx_fail += n;
		if (tx_fail <= 4) {
			LOG("t=%u ms: htt tx: %u frame(s) status %u", g_ms, n, st);
		}
	}
}

/* ---- WMI commands for the join (layouts: ath10k wmi-tlv) */
static bool
w_vdev_start(uint32_t freq, uint32_t bcn, uint32_t dtim)
{
	uint8_t m[4 + 72 + 4 + 24 + 4] = { 0 }, *p;
	p = wmi_put_tlv(m, TAG_VDEV_START, 72);
	p = w_p32(p, 0);
	p = w_p32(p, 0);
	p = w_p32(p, bcn);
	p = w_p32(p, dtim);
	p = w_p32(p, 0);
	p += 36 + 16;                               /* ssid (empty for a station), tx rate/power, noa, hw ack */
	p = w_channel(p, freq);
	wmi_put_tlv(p, TAG_ARRAY_STRUCT, 0);
	return wmi_send(CMD_VDEV_START, m, sizeof(m));
}

static bool
w_vdev_simple(uint32_t cmd, uint16_t tag)
{
	uint8_t m[8], *p = wmi_put_tlv(m, tag, 4);
	w_p32(p, 0);
	return wmi_send(cmd, m, sizeof(m));
}

static bool
w_peer(uint32_t cmd, uint16_t tag, bool create)
{
	uint8_t m[4 + 16] = { 0 }, *p = wmi_put_tlv(m, tag, create ? 16 : 12);
	p = w_p32(p, 0);
	p = w_pmac(p, s_bssid);
	if (create) {
		w_p32(p, 0);
	}
	return wmi_send(cmd, m, create ? 20 : 16);
}

static bool
w_peer_param(uint32_t param, uint32_t value)
{
	uint8_t m[4 + 20], *p = wmi_put_tlv(m, TAG_PEER_SET_PARAM, 20);
	p = w_p32(p, 0);
	p = w_pmac(p, s_bssid);
	p = w_p32(p, param);
	w_p32(p, value);
	return wmi_send(CMD_PEER_SET_PARAM, m, sizeof(m));
}

static bool
w_ps_off(void)
{
	uint8_t m[12], *p = wmi_put_tlv(m, TAG_STA_PS_MODE, 8);
	p = w_p32(p, 0);
	w_p32(p, 0);
	return wmi_send(CMD_STA_PS_MODE, m, sizeof(m));
}

static bool
w_mgmt_tx(const uint8_t *f, uint32_t len)
{
	uint8_t m[4 + 28 + 4 + 64] = { 0 }, *p;
	uint32_t buf = (MIN(len, 64u) + 3) & ~3u;
	if (s_mgmt_va == NULL) {
		s_mgmt_va = (uint8_t *)pool_alloc(0x1000, &s_mgmt_pa);
	}
	if (s_mgmt_va == NULL || len > 0x1000 - 8) {
		return false;
	}
	bzero(s_mgmt_va, ((len + 3) & ~3u) + 4);
	memcpy(s_mgmt_va, f, len);
	mb();
	p = wmi_put_tlv(m, TAG_MGMT_TX, 28);
	p = w_p32(p, 0);
	p = w_p32(p, ++s_desc);
	p = w_p32(p, 0);
	p = put64(p, s_mgmt_pa);
	p = w_p32(p, len);
	p = w_p32(p, buf);
	p = wmi_put_tlv(p, TAG_ARRAY_BYTE, buf);
	memcpy(p, s_mgmt_va, buf);
	return wmi_send(CMD_MGMT_TX_SEND, m, 4 + 28 + 4 + buf);
}

static uint32_t
w_ap_rates(uint8_t *out)
{
	static const uint8_t ids[2] = { 1, 50 };
	uint32_t n = 0;
	for (int k = 0; k < 2; k++) {
		const uint8_t *ie = w_find_ie(s_body, s_body_len, ids[k]);
		for (uint32_t i = 0; ie != NULL && i < ie[1] && n < 16; i++) {
			out[n++] = ie[2 + i];
		}
	}
	return n;
}

static bool
w_peer_assoc(uint32_t caps)
{
	uint8_t m[4 + 76 + 4 + 16 + 4 + 4 + 16] = { 0 }, *p, *r, rates[16];
	uint32_t n = w_ap_rates(rates), rl = (MIN(n, 16u) + 3) & ~3u;
	p = wmi_put_tlv(m, TAG_PEER_ASSOC, 76);
	p = w_pmac(p, s_bssid);
	p = w_p32(p, 0);
	p = w_p32(p, 1);                            /* new assoc */
	p = w_p32(p, s_aid);
	p = w_p32(p, PEER_FLAG_AUTH | (s_rsn ? PEER_FLAG_NEED_PTK_4WAY : 0));
	p = w_p32(p, caps);
	p = w_p32(p, 1);                            /* listen interval */
	p += 4 * 6;                                 /* ht caps, max mpdu, density, rate caps; nss below */
	p -= 4 * 2;
	p = w_p32(p, 1);                            /* nss */
	p = w_p32(p, 0);                            /* vht caps */
	p = w_p32(p, s_freq < 4000 ? 1 : 0);        /* phy mode: 11g / 11a */
	p += 8;
	p = w_p32(p, MIN(n, 16u));
	p = w_p32(p, 0);
	r = wmi_put_tlv(p, TAG_ARRAY_BYTE, rl);
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint8_t v = rates[i] & 0x7F;
		r[i] = (v == 2 || v == 4 || v == 11 || v == 22) ? (uint8_t)(v | 0x80) : v;
	}
	p = r + rl;
	p = wmi_put_tlv(p, TAG_ARRAY_BYTE, 0);
	wmi_put_tlv(p, TAG_VHT_RATE_SET, 16);
	return wmi_send(CMD_PEER_ASSOC, m, 4 + 76 + 4 + rl + 4 + 4 + 16);
}

static bool
w_install_key(bool group, uint32_t idx, uint32_t cipher, const uint8_t *key, uint32_t klen)
{
	uint8_t m[4 + 92 + 4 + 32] = { 0 }, *p;
	uint32_t kl = (klen + 3) & ~3u;
	p = wmi_put_tlv(m, TAG_VDEV_INSTALL_KEY, 92);
	p = w_p32(p, 0);
	p = w_pmac(p, s_bssid);
	p = w_p32(p, idx);
	p = w_p32(p, group ? 1 : 0);
	p = w_p32(p, cipher);
	p += 3 * 8 + 16 + 16;
	p = w_p32(p, klen);
	p = w_p32(p, cipher == WMI_CIPHER_TKIP ? 8 : 0);
	p = w_p32(p, cipher == WMI_CIPHER_TKIP ? 8 : 0);
	p = wmi_put_tlv(p, TAG_ARRAY_BYTE, kl);
	memcpy(p, key, klen);
	return wmi_send(CMD_VDEV_INSTALL_KEY, m, 4 + 92 + 4 + kl);
}

/* ---- 802.11 management frames */
static uint8_t *
w_mgmt_hdr(uint8_t *f, uint8_t fc)
{
	bzero(f, 24);
	f[0] = fc;
	memcpy(f + 4, s_bssid, 6);
	memcpy(f + 10, our_mac, 6);
	memcpy(f + 16, s_bssid, 6);
	return f + 24;
}

static bool
w_send_auth(void)
{
	uint8_t f[30], *b = w_mgmt_hdr(f, FC_AUTH);
	bzero(b, 6);
	b[2] = 1;                                   /* open system, transaction 1 */
	return w_mgmt_tx(f, sizeof(f));
}

static void
w_build_assoc_req(void)
{
	uint8_t *f = s_assoc_req, *p = w_mgmt_hdr(f, FC_ASSOC_REQ), rates[16];
	uint32_t n = w_ap_rates(rates), cap = 0x0001 | 0x0020 | 0x0400;   /* ESS, short preamble, short slot */
	if (s_rsn) {
		cap |= 0x0010;
	}
	*p++ = (uint8_t)cap;
	*p++ = (uint8_t)(cap >> 8);
	*p++ = 10;
	*p++ = 0;
	*p++ = 0;
	*p++ = s_ssid_len;
	memcpy(p, s_ssid, s_ssid_len);
	p += s_ssid_len;
	*p++ = 1;
	*p++ = (uint8_t)MIN(n, 8u);
	for (uint32_t k = 0; k < n && k < 8; k++) {
		*p++ = rates[k];
	}
	if (n > 8) {
		*p++ = 50;
		*p++ = (uint8_t)(n - 8);
		for (uint32_t k = 8; k < n; k++) {
			*p++ = rates[k];
		}
	}
	if (s_rsn) {
		memcpy(p, s_rsn_ie, sizeof(s_rsn_ie));
		p += sizeof(s_rsn_ie);
	}
	s_assoc_req_len = (uint32_t)(p - f);
}

/* ---- Ethernet <-> native wifi */
static void
w_link(bool up)
{
	if (lav_wlan_link_hook != NULL) {
		lav_wlan_link_hook(up);
	}
}

/* an Ethernet frame (dst, src, type, payload) to the AP as a to-DS data frame */
static bool
w_tx_ether(const uint8_t *e, size_t len, bool clear)
{
	uint8_t f[TX_SLOT_SIZE];
	if (len < 14 || len - 14 + 24 + 8 > sizeof(f)) {
		return false;
	}
	bzero(f, 24);
	f[0] = 0x08;                                /* data */
	f[1] = (uint8_t)(0x01 | (s_ptk_set && !clear ? 0x40 : 0));   /* to DS (+ protected once keyed) */
	memcpy(f + 4, s_bssid, 6);                  /* addr1: the AP */
	memcpy(f + 10, our_mac, 6);                 /* addr2: us */
	memcpy(f + 16, e, 6);                       /* addr3: the destination */
	static const uint8_t snap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
	memcpy(f + 24, snap, 6);
	memcpy(f + 30, e + 12, 2);                  /* ethertype */
	memcpy(f + 32, e + 14, len - 14);
	return htt_tx_frame(f, (uint32_t)(len - 14 + 32), clear);
}

/* ---- WPA2 4-way handshake (EAPOL-Key, descriptor version 2: HMAC-SHA1-128 MIC, AES key wrap) */
static void w_join_end(int result);

static void
w_eapol_send(uint16_t info, const uint8_t *nonce, const uint8_t *data, uint16_t dlen)
{
	uint8_t e[14 + 4 + 95 + 64] = { 0 }, *k = e + 14 + 4, mic[20];
	memcpy(e, s_bssid, 6);
	memcpy(e + 6, our_mac, 6);
	e[12] = 0x88;
	e[13] = 0x8E;
	uint16_t body = (uint16_t)(95 + dlen);
	e[14] = 1;                                  /* EAPOL version */
	e[15] = 3;                                  /* key */
	e[16] = (uint8_t)(body >> 8);
	e[17] = (uint8_t)body;
	k[0] = 2;                                   /* RSN key descriptor */
	k[1] = (uint8_t)(info >> 8);
	k[2] = (uint8_t)info;
	k[3] = 0;                                   /* key length 0 (from the STA) */
	k[4] = 0;
	for (int i = 0; i < 8; i++) {
		k[5 + i] = (uint8_t)(s_replay >> (56 - 8 * i));
	}
	if (nonce != NULL) {
		memcpy(k + 13, nonce, 32);
	}
	k[93] = (uint8_t)(dlen >> 8);
	k[94] = (uint8_t)dlen;
	if (dlen) {
		memcpy(k + 95, data, dlen);
	}
	w_hmac_sha1(s_ptk, 16, e + 14, 4 + body, NULL, 0, NULL, 0, mic);
	memcpy(k + 77, mic, 16);
	(void)w_tx_ether(e, 14 + 4 + body, true);
}

static bool
w_eapol_mic_ok(uint8_t *eapol, size_t len)
{
	uint8_t want[16], got[20];
	if (len < 4 + 95) {
		return false;
	}
	memcpy(want, eapol + 4 + 77, 16);
	bzero(eapol + 4 + 77, 16);
	w_hmac_sha1(s_ptk, 16, eapol, len, NULL, 0, NULL, 0, got);
	memcpy(eapol + 4 + 77, want, 16);
	return memcmp(want, got, 16) == 0;
}

static void
w_eapol_rx(const uint8_t *e, size_t elen)
{
	uint8_t frame[512];
	const uint8_t *src = e + 6;
	if (s_state != S_4WAY || elen < 14 + 4 + 95 || elen - 14 > sizeof(frame) || memcmp(src, s_bssid, 6) != 0) {
		return;
	}
	size_t len = elen - 14;
	memcpy(frame, e + 14, len);
	uint8_t *k = frame + 4;
	if (frame[1] != 3 || k[0] != 2) {
		return;
	}
	uint16_t info = (uint16_t)(k[1] << 8 | k[2]), dlen = (uint16_t)(k[93] << 8 | k[94]);
	uint64_t replay = 0;
	for (int i = 0; i < 8; i++) {
		replay = replay << 8 | k[5 + i];
	}
	if (95 + (size_t)dlen > len - 4) {
		return;
	}
	bool pairwise = info & 0x0008, ack = info & 0x0080, has_mic = info & 0x0100, install = info & 0x0040;
	if (pairwise && ack && !has_mic) {
		/* message 1: ANonce -> PTK, answer with message 2 */
		if (++s_msg1s > 3) {
			LOG("t=%u ms: wpa: the AP keeps sending message 1: wrong passphrase", g_ms);
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		memcpy(s_anonce, k + 13, 32);
		read_random(s_snonce, 32);
		uint8_t data[76];
		const uint8_t *aa = s_bssid, *spa = our_mac;
		bool amin = memcmp(aa, spa, 6) < 0, nmin = memcmp(s_anonce, s_snonce, 32) < 0;
		memcpy(data, amin ? aa : spa, 6);
		memcpy(data + 6, amin ? spa : aa, 6);
		memcpy(data + 12, nmin ? s_anonce : s_snonce, 32);
		memcpy(data + 44, nmin ? s_snonce : s_anonce, 32);
		w_prf(s_pmk, 32, "Pairwise key expansion", data, sizeof(data), s_ptk, 48);
		w_eapol_send(0x010A, s_snonce, s_rsn_ie, sizeof(s_rsn_ie));
		LOG("t=%u ms: wpa: message 1 -> message 2 sent", g_ms);
		return;
	}
	if (pairwise && ack && has_mic && install) {
		/* message 3: check, unwrap the GTK, answer with message 4, install the keys */
		if (!w_eapol_mic_ok(frame, len)) {
			LOG("t=%u ms: wpa: message 3 MIC wrong: wrong passphrase", g_ms);
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		uint8_t plain[256];
		uint8_t gtk[32], gtk_len = 0, gtk_idx = 1;
		if ((info & 0x1000) && dlen >= 24 && dlen <= sizeof(plain) + 8 && aes_unwrap(s_ptk + 16, k + 95, dlen, plain)) {
			for (uint32_t o = 0; o + 2 <= (uint32_t)dlen - 8 && o + 2 + plain[o + 1] <= (uint32_t)dlen - 8; o += 2 + plain[o + 1]) {
				if (plain[o] == 0xDD && plain[o + 1] >= 6 && plain[o + 2] == 0x00 && plain[o + 3] == 0x0F &&
				    plain[o + 4] == 0xAC && plain[o + 5] == 0x01) {
					gtk_idx = plain[o + 6] & 3;
					gtk_len = (uint8_t)MIN((uint32_t)plain[o + 1] - 6, 32u);
					memcpy(gtk, plain + o + 8, gtk_len);
				}
			}
		}
		w_eapol_send(0x030A, NULL, NULL, 0);
		wlan_wait(5);                             /* message 4 out in the clear before the keys go in */
		w_install_key(false, 0, WMI_CIPHER_CCMP, s_ptk + 32, 16);
		if (gtk_len != 0) {
			w_install_key(true, gtk_idx, s_group_cipher == 2 ? WMI_CIPHER_TKIP : WMI_CIPHER_CCMP, gtk, gtk_len);
		}
		w_peer_param(PEER_PARAM_AUTHORIZE, 1);
		s_ptk_set = true;
		bzero(gtk, sizeof(gtk));
		LOG("t=%u ms: *** WPA2 keys installed (group key %s, idx %u) ***", g_ms, gtk_len ? "yes" : "NO", gtk_idx);
		w_join_end(0);
		return;
	}
}

/* ---- the join, step by step from the modem thread */
static void
w_teardown(void)
{
	if (s_state >= S_START) {
		if (s_state >= S_4WAY) {
			w_vdev_simple(CMD_VDEV_DOWN, TAG_VDEV_DOWN);
		}
		if (s_state >= S_AUTH) {
			w_peer(CMD_PEER_DELETE, TAG_PEER_DELETE, false);
		}
		w_vdev_simple(CMD_VDEV_STOP, TAG_VDEV_STOP);
	}
	if (s_state == S_UP) {
		w_link(false);
	}
	s_state = S_IDLE;
	s_ptk_set = false;
}

static void
w_join_end(int result)
{
	if (result != 0) {
		LOG("t=%u ms: join: failed (%d) in state %u", g_ms, result, s_state);
		w_teardown();
	} else {
		s_state = S_UP;
		LOG("t=%u ms: *** joined %.*s ***", g_ms, (int)s_ssid_len, s_ssid);
		w_link(true);
	}
	bzero(s_pmk, sizeof(s_pmk));
	s_result = result;
	s_join_done++;
}

static void
w_join_begin(void)
{
	/* the AP: the strongest one heard with that name (or the BSSID asked for) */
	int best = -1;
	for (uint32_t i = 0; i < nbss; i++) {
		if (bss[i].raw_ssid_len == s_ssid_len && memcmp(bss[i].raw_ssid, s_ssid, s_ssid_len) == 0 &&
		    (best < 0 || bss[i].rssi > bss[best].rssi)) {
			best = (int)i;
		}
	}
	bool want_bssid = false;
	for (int i = 0; i < 6; i++) {
		want_bssid |= s_bssid[i] != 0;
	}
	if (want_bssid) {
		for (uint32_t i = 0; i < nbss; i++) {
			if (memcmp(bss[i].bssid, s_bssid, 6) == 0) {
				best = (int)i;
			}
		}
	}
	if (best < 0) {
		LOG("join: no such network heard");
		w_join_end(ENOENT);
		return;
	}
	memcpy(s_bssid, bss[best].bssid, 6);
	s_freq = bss[best].freq;
	s_body_len = bss[best].ie_len;
	memcpy(s_body, bss[best].ie, s_body_len);
	const uint8_t *rsn = w_find_ie(s_body, s_body_len, 48);
	s_rsn = rsn != NULL;
	s_group_cipher = (rsn != NULL && rsn[1] >= 8) ? rsn[2 + 2 + 3] : 4;
	static const uint8_t hdr[4] = { 48, 20, 1, 0 };
	memcpy(s_rsn_ie, hdr, 4);
	uint8_t *q = s_rsn_ie + 4;
	*q++ = 0x00; *q++ = 0x0F; *q++ = 0xAC; *q++ = s_group_cipher;
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0F; *q++ = 0xAC; *q++ = 4;   /* pairwise CCMP */
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0F; *q++ = 0xAC; *q++ = 2;   /* AKM PSK */
	*q++ = 0; *q++ = 0;
	uint32_t bcn = bss[best].bintval ? bss[best].bintval : 100, dtim = 1;
	const uint8_t *tim = w_find_ie(s_body, s_body_len, 5);
	if (tim != NULL && tim[1] >= 2 && tim[3] != 0) {
		dtim = tim[3];
	}
	s_msg1s = 0;
	s_start_resp = false;
	LOG("t=%u ms: join: %.*s %02x:%02x:%02x:**:**:** %u MHz %s", g_ms, (int)s_ssid_len, s_ssid, s_bssid[0], s_bssid[1],
	    s_bssid[2], s_freq, s_rsn ? "WPA2" : "open");
	w_ps_off();
	if (!w_vdev_start(s_freq, bcn, dtim)) {
		w_join_end(EIO);
		return;
	}
	s_state = S_START;
	s_deadline = g_ms + 1500;
}

static void
w_assoc_mgmt_rx(const uint8_t *f, uint32_t len)
{
	if (len < 26 || s_state == S_IDLE || memcmp(f + 10, s_bssid, 6) != 0) {
		return;
	}
	uint8_t fc = f[0];
	uint16_t v = (uint16_t)(f[24] | f[25] << 8);
	if (fc == FC_AUTH && s_state == S_AUTH && len >= 30 && f[26] == 2) {
		v = (uint16_t)(f[28] | f[29] << 8);
		LOG("t=%u ms: join: auth reply status %u", g_ms, v);
		if (v != 0) {
			w_join_end(ECONNREFUSED);
			return;
		}
		s_state = S_ASSOC;
		s_tries = 1;
		w_build_assoc_req();
		w_mgmt_tx(s_assoc_req, s_assoc_req_len);
		s_deadline = g_ms + 400;
	} else if (fc == FC_ASSOC_RESP && s_state == S_ASSOC && len >= 30) {
		v = (uint16_t)(f[26] | f[27] << 8);
		s_aid = (uint32_t)(f[28] | f[29] << 8) & 0x3FFF;
		LOG("t=%u ms: join: assoc reply status %u aid %u", g_ms, v, s_aid);
		if (v != 0) {
			w_join_end(ECONNREFUSED);
			return;
		}
		w_peer_assoc((uint32_t)(f[24] | f[25] << 8));
		uint8_t m[20], *p = wmi_put_tlv(m, TAG_VDEV_UP, 16);
		p = w_p32(p, 0);
		p = w_p32(p, s_aid);
		w_pmac(p, s_bssid);
		wmi_send(CMD_VDEV_UP, m, sizeof(m));
		if (!s_rsn) {
			w_peer_param(PEER_PARAM_AUTHORIZE, 1);
			s_state = S_4WAY;                   /* (teardown order) */
			w_join_end(0);
		} else {
			s_state = S_4WAY;
			s_deadline = g_ms + 8000;
			LOG("t=%u ms: join: associated, waiting for the 4-way handshake", g_ms);
		}
	} else if (fc == FC_DEAUTH || fc == FC_DISASSOC) {
		LOG("t=%u ms: join: the AP ended the link, reason %u (state %u)", g_ms, v, s_state);
		if (s_state == S_UP) {
			w_teardown();
		} else {
			w_join_end(s_state == S_4WAY ? EAUTH : ECONNREFUSED);
		}
	}
}

static void
w_join_event(uint32_t id, const uint8_t *t, uint32_t len)
{
	uint16_t l = 0;
	uint32_t v[4] = { 0 };
	if (len >= 4) {
		memcpy(&l, t, 2);
	}
	if (len < 4u + l) {
		return;
	}
	memcpy(v, t + 4, MIN((uint32_t)l, (uint32_t)sizeof(v)));
	if (id == 0x5001 && l >= 16) {             /* VDEV_START_RESP {vdev, req, type, status} */
		s_start_status = (int32_t)v[3];
		s_start_resp = true;
	} else if (id == 0x6001 && s_state == S_UP) {   /* PEER_STA_KICKOUT */
		LOG("t=%u ms: join: peer kickout", g_ms);
		w_teardown();
	}
}

/* every pass of the modem loop */
static void
w_join_poll(void)
{
	if (s_leave_asked) {
		s_leave_asked = false;
		w_teardown();
	}
	if (s_join_asked && !scanning) {
		s_join_asked = false;
		w_teardown();
		w_join_begin();
		return;
	}
	if (s_state == S_START) {
		if (s_start_resp) {
			if (s_start_status != 0) {
				w_join_end(EIO);
				return;
			}
			s_state = S_AUTH;
			s_tries = 1;
			w_peer(CMD_PEER_CREATE, TAG_PEER_CREATE, true);
			w_send_auth();
			s_deadline = g_ms + 400;
		} else if (g_ms > s_deadline) {
			w_join_end(ETIMEDOUT);
		}
	} else if ((s_state == S_AUTH || s_state == S_ASSOC) && g_ms > s_deadline) {
		if (s_tries >= 4) {
			w_join_end(ETIMEDOUT);
		} else {
			s_tries++;
			if (s_state == S_AUTH) {
				w_send_auth();
			} else {
				w_mgmt_tx(s_assoc_req, s_assoc_req_len);
			}
			s_deadline = g_ms + 400;
		}
	} else if (s_state == S_4WAY && g_ms > s_deadline) {
		LOG("t=%u ms: join: no 4-way handshake (%u message 1s)", g_ms, s_msg1s);
		w_join_end(s_msg1s != 0 ? EAUTH : ETIMEDOUT);
	}
}

/* a received data frame (native wifi, from the HTT rx ring) */
static void
w_rx_native(const uint8_t *f, uint32_t len)
{
	uint8_t e[14 + 1600];
	if (len < 24 + 8 || (f[0] & 0x0C) != 0x08) {
		return;                                 /* data frames only */
	}
	uint32_t hl = ((f[1] & 3) == 3) ? 30 : 24;
	const uint8_t *da = f + 4, *sa = (f[1] & 2) ? f + 16 : f + 10;   /* from DS: addr3 is the source */
	const uint8_t *llc = f + hl;
	if (len < hl + 8 || llc[0] != 0xAA || llc[1] != 0xAA || llc[2] != 0x03) {
		return;
	}
	uint32_t plen = len - hl - 8;
	if (plen > 1600 - 0) {
		return;
	}
	memcpy(e, da, 6);
	memcpy(e + 6, sa, 6);
	memcpy(e + 12, llc + 6, 2);
	memcpy(e + 14, llc + 8, plen);
	if (e[12] == 0x88 && e[13] == 0x8E) {
		w_eapol_rx(e, 14 + plen);
		return;
	}
	if (s_state == S_UP && lav_wlan_rx_hook != NULL) {
		rx_up++;
		lav_wlan_rx_hook(e, 14 + plen);
	}
}

/* ---- the C API */
int lav_wlan_join(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pass, unsigned pass_len);
int lav_wlan_join_pmk(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t pmk[32]);
int lav_wlan_leave(void);
bool lav_wlan_joined(void);
bool lav_wlan_transmit(const uint8_t *frame, size_t length);

static int w_join_with(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pmk);

/* Blocks until joined or failed (EAUTH: wrong passphrase; ENOENT: not heard; ETIMEDOUT). */
int
lav_wlan_join(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pass, unsigned pass_len)
{
	static bool tested, crypto_ok;
	if (!api_ready || ssid_len == 0 || ssid_len > 32) {
		return api_ready ? EINVAL : ENXIO;
	}
	if (!tested) {
		tested = true;
		crypto_ok = w_crypto_selftest();
	}
	if (pass_len != 0 && (!crypto_ok || pass_len < 8 || pass_len > 63)) {
		return crypto_ok ? EINVAL : EIO;
	}
	uint8_t pmk[32] = { 0 };
	if (pass_len != 0) {
		w_pbkdf2_pmk(pass, pass_len, ssid, ssid_len, pmk);
	}
	int r = w_join_with(ssid, ssid_len, bssid, pass_len != 0 ? pmk : NULL);
	bzero(pmk, sizeof(pmk));
	return r;
}

/* the same with the PMK already made of the passphrase (what wifid hands over) */
int
lav_wlan_join_pmk(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t pmk[32])
{
	if (!api_ready || ssid_len == 0 || ssid_len > 32) {
		return api_ready ? EINVAL : ENXIO;
	}
	return w_join_with(ssid, ssid_len, bssid, pmk);
}

static int
w_join_with(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pmk)
{
	while (s_state != S_IDLE && s_state != S_UP && s_join_asked) {
		wlan_wait(50);
	}
	memcpy(s_ssid, ssid, ssid_len);
	s_ssid_len = (uint8_t)ssid_len;
	if (bssid != NULL) {
		memcpy(s_bssid, bssid, 6);
	} else {
		bzero(s_bssid, 6);
	}
	if (pmk != NULL) {
		memcpy(s_pmk, pmk, 32);
	} else {
		bzero(s_pmk, 32);
	}
	uint32_t before = s_join_done;
	s_join_asked = true;
	for (int i = 0; i < 300 && s_join_done == before; i++) {   /* 30 s */
		wlan_wait(100);
	}
	return s_join_done != before ? s_result : ETIMEDOUT;
}

int
lav_wlan_leave(void)
{
	s_leave_asked = true;
	return 0;
}

bool
lav_wlan_joined(void)
{
	return s_state == S_UP;
}

/* frames from the network stack wait here for the modem thread */
#define ETXQ 64
static struct { uint16_t len; uint8_t d[1514]; } etxq[ETXQ];
static volatile uint32_t etxq_head, etxq_tail;
LCK_GRP_DECLARE(wlan_etxq_lck_grp, "lavender_wlan_etxq");
LCK_MTX_DECLARE(etxq_mtx, &wlan_etxq_lck_grp);

bool
lav_wlan_transmit(const uint8_t *frame, size_t length)
{
	if (s_state != S_UP || length < 14 || length > 1514) {
		return false;
	}
	bool ok = false;
	lck_mtx_lock(&etxq_mtx);
	if (etxq_tail - etxq_head < ETXQ) {
		uint32_t i = etxq_tail % ETXQ;
		etxq[i].len = (uint16_t)length;
		memcpy(etxq[i].d, frame, length);
		etxq_tail++;
		ok = true;
	}
	lck_mtx_unlock(&etxq_mtx);
	if (!ok) {
		tx_drop++;
	}
	return ok;
}

static void
w_tx_pump(void)
{
	static uint8_t one[1514];
	for (int n = 0; n < 16 && etxq_head != etxq_tail; n++) {
		uint16_t len;
		lck_mtx_lock(&etxq_mtx);
		uint32_t i = etxq_head % ETXQ;
		len = etxq[i].len;
		memcpy(one, etxq[i].d, len);
		lck_mtx_unlock(&etxq_mtx);
		if (s_state != S_UP || !w_tx_ether(one, len, false)) {
			if (s_state != S_UP) {
				lck_mtx_lock(&etxq_mtx);
				etxq_head = etxq_tail;          /* not joined: drop them */
				lck_mtx_unlock(&etxq_mtx);
			}
			break;
		}
		lck_mtx_lock(&etxq_mtx);
		etxq_head++;
		lck_mtx_unlock(&etxq_mtx);
	}
}

static void
wmi_rx(const uint8_t *d, uint32_t len)
{
	uint32_t id;
	if (len < 4) {
		return;
	}
	memcpy(&id, d, 4);
	id &= 0xFFFFFF;
	switch (id) {
	case WMI_EV_SERVICE_AVAILABLE: {
		uint16_t tag;
		memcpy(&tag, d + 6, 2);
		if (len >= 12 + sizeof(wmi_svc_ext) && tag == TAG_SERVICE_AVAILABLE) {
			memcpy(wmi_svc_ext, d + 12, sizeof(wmi_svc_ext));
		}
		break;
	}
	case WMI_EV_SERVICE_READY:
		LOG("t=%u ms: wmi: SERVICE_READY, %u bytes", g_ms, len);
		wmi_svc_ready(d + 4, len - 4);
		if (!wmi_init_sent) {
			wmi_send_init();
		}
		break;
	case WMI_EV_READY:
		for (uint32_t o = 4; o + 4 <= len;) {
			uint16_t l, tag;
			memcpy(&l, d + o, 2);
			memcpy(&tag, d + o + 2, 2);
			if (o + 4 + l > len) {
				break;
			}
			if (tag == TAG_READY_EVENT && l >= 24 + 8 + 4) {
				memcpy(wmi_mac, d + o + 4 + 24, 6);
				if ((wmi_mac[0] | wmi_mac[1] | wmi_mac[2] | wmi_mac[3] | wmi_mac[4] | wmi_mac[5]) != 0 &&
				    (wmi_mac[0] & 1) == 0) {
					memcpy(our_mac, wmi_mac, 6);
				}
				wmi_ready = true;
			}
			o += 4 + l;
		}
		LOG("t=%u ms: *** WMI READY (fw MAC %02x:%02x:%02x:%02x:%02x:%02x) ***", g_ms, wmi_mac[0], wmi_mac[1],
		    wmi_mac[2], wmi_mac[3], wmi_mac[4], wmi_mac[5]);
		if (wmi_ready) {
			htt_start();                        /* the host rx ring first, then the scan */
		}
		break;
	case WMI_EV_SCAN:
		scan_event(d + 4, len - 4);
		break;
	case WMI_EV_MGMT_RX:
		scan_mgmt_rx(d + 4, len - 4);
		break;
	case 0x5001:                                /* VDEV_START_RESP */
	case 0x6001:                                /* PEER_STA_KICKOUT */
		w_join_event(id, d + 4, len - 4);
		break;
	default:
		break;
	}
}

/* from the watch loop */
static uint32_t
wlan_radio_poll(unsigned ms)
{
	(void)ms;
	if (!ce_up) {
		return 0;
	}
	uint32_t activity = 0;
	for (unsigned burst = 0; burst < 32; burst++) {
		uint32_t got = ce_poll();
		activity += got;
		htt_poll();
		if (got == 0 && (gicd_ce_pending() == 0)) {
			break;
		}
	}
	if (scan_started && !api_ready) {
		api_ready = true;
		LOG("t=%u ms: wlan: radio ready for the rest of the kernel", g_ms);
		if (lav_wlan_ready_hook != NULL) {
			lav_wlan_ready_hook();
		}
	}
	if (api_ready) {
		w_join_poll();
		w_tx_pump();
	}
	if (scan_started && !scanning && api_scan_asked && (s_state == S_IDLE || s_state == S_UP)) {
		api_scan_asked = false;
		next_scan_ms = 0;
		scanning = scan_send_start();
		if (!scanning) {
			api_scans_done++;
		}
	}
	if (scan_started && !scanning && next_scan_ms != 0 && g_ms >= next_scan_ms) {
		next_scan_ms = 0;
		scanning = scan_send_start();
		LOG("t=%u ms: scan: passive scan %u %s", g_ms, scans + 1, scanning ? "requested" : "FAILED");
	}
	return activity;
}

/* =========================================================================
 * en0 (lavender_net) + Apple80211 station (lavender_sta) bridge
 * ========================================================================= */

static bool lavender_wifi_powered = true;
static bool lavender_wifi_attached = false;
static bool lavender_wifi_radio_ready = false;
static struct lavender_net_link lavender_wifi_net_link;
static struct lavender_sta_ops lavender_wifi_sta_ops;

static bool
lavender_wifi_net_tx(mbuf_t packet, size_t length)
{
	uint8_t frame[LAVENDER_NET_FRAME_MAX];

	if (!lavender_wifi_radio_ready || length < 14 || length > sizeof(frame)) {
		return false;
	}
	if (mbuf_copydata(packet, 0, length, frame) != 0) {
		return false;
	}
	return lav_wlan_transmit(frame, length);
}

static void
lavender_wifi_rx_cb(const uint8_t *frame, size_t length)
{
	lavender_net_input(frame, length);
}

static void
lavender_wifi_link_cb(bool up)
{
	lavender_net_link_state(up);
	if (!up && s_state == S_IDLE && !s_leave_asked) {
		lavender_sta_lost(ENETRESET);
	}
}

static int
lavender_wifi_sta_power(bool on)
{
	lavender_wifi_powered = on;
	if (!on && lavender_wifi_radio_ready && lav_wlan_joined()) {
		(void)lav_wlan_leave();
	}
	return 0;
}

static int
lavender_wifi_sta_scan(const struct lavender_sta_scan *what)
{
	if (!lavender_wifi_powered) {
		return ENETDOWN;
	}
	if (!lavender_wifi_radio_ready) {
		return EAGAIN;
	}
	if (what != NULL && what->ssid_length > 0 && what->ssid_length <= 32) {
		memcpy(api_scan_ssid, what->ssid, what->ssid_length);
		api_scan_ssid_len = what->ssid_length;
	} else {
		api_scan_ssid_len = 0;
	}
	int err = lav_wlan_scan();
	api_scan_ssid_len = 0;
	return err;
}

static void
lavender_wifi_sta_heard(void (*each)(const struct lavender_sta_bss *bss, void *context), void *context)
{
	struct lav_wlan_bss tb;
	struct lavender_sta_bss lb;

	for (unsigned i = 0; lav_wlan_heard(i, &tb); i++) {
		bzero(&lb, sizeof(lb));
		memcpy(lb.bssid, tb.bssid, 6);
		memcpy(lb.ssid, tb.ssid, tb.ssid_length);
		lb.ssid_length = tb.ssid_length;
		lb.frequency = tb.frequency;
		lb.rssi = tb.rssi;
		lb.noise = -95;
		lb.beacon_interval = tb.beacon_interval;
		lb.capability = tb.capability;
		lb.age_ms = tb.age_ms;
		lb.elements_length = MIN(tb.elements_length, (uint16_t)sizeof(lb.elements));
		memcpy(lb.elements, tb.elements, lb.elements_length);
		each(&lb, context);
	}
}

static int
lavender_wifi_sta_join(const struct lavender_sta_join *what)
{
	if (what == NULL || what->ssid_length == 0 || what->ssid_length > 32) {
		return EINVAL;
	}
	if (!lavender_wifi_powered || !lavender_wifi_radio_ready) {
		return ENETDOWN;
	}
	const uint8_t *bssid = NULL;
	if ((what->bssid[0] | what->bssid[1] | what->bssid[2] |
	     what->bssid[3] | what->bssid[4] | what->bssid[5]) != 0) {
		bssid = what->bssid;
	}
	if (what->security == LAVENDER_STA_OPEN) {
		return lav_wlan_join(what->ssid, what->ssid_length, bssid, NULL, 0);
	}
	if (what->passphrase_length > 0) {
		return lav_wlan_join(what->ssid, what->ssid_length, bssid,
		    what->passphrase, what->passphrase_length);
	}
	return lav_wlan_join_pmk(what->ssid, what->ssid_length, bssid, what->pmk);
}

static int
lavender_wifi_sta_leave(void)
{
	if (!lavender_wifi_radio_ready) {
		return 0;
	}
	return lav_wlan_leave();
}

static void
lavender_wifi_sta_state(struct lavender_sta_state *st)
{
	bzero(st, sizeof(*st));
	if (!lavender_wifi_powered) {
		st->phase = LAVENDER_STA_OFF;
		return;
	}
	if (!lavender_wifi_radio_ready) {
		st->phase = LAVENDER_STA_IDLE;
		return;
	}
	if (s_state == S_UP) {
		st->phase = LAVENDER_STA_JOINED;
	} else if (s_state != S_IDLE) {
		st->phase = LAVENDER_STA_JOINING;
	} else if (scanning) {
		st->phase = LAVENDER_STA_SCANNING;
	} else {
		st->phase = LAVENDER_STA_IDLE;
	}
	if (s_state != S_IDLE) {
		memcpy(st->bss.bssid, s_bssid, 6);
		memcpy(st->bss.ssid, s_ssid, s_ssid_len);
		st->bss.ssid_length = s_ssid_len;
		st->bss.frequency = s_freq;
		st->bss.rssi = -55;
		st->bss.noise = -95;
		st->bss.beacon_interval = 100;
		st->bss.capability = s_rsn ? 0x0411u : 0x0401u;
		for (uint32_t i = 0; i < nbss; i++) {
			if (memcmp(bss[i].bssid, s_bssid, 6) == 0) {
				st->bss.rssi = bss[i].rssi;
				st->bss.beacon_interval = bss[i].bintval;
				st->bss.capability = bss[i].capab;
				st->bss.elements_length = MIN(bss[i].ie_len, (uint16_t)sizeof(st->bss.elements));
				memcpy(st->bss.elements, bss[i].ie, st->bss.elements_length);
				break;
			}
		}
	}
	st->last_error = s_result;
}

static unsigned
lavender_wifi_sta_channels(struct lavender_sta_channel *channels, unsigned most)
{
	unsigned n = MIN((unsigned)NFREQ, most);

	for (unsigned i = 0; i < n; i++) {
		channels[i].frequency = scan_freqs[i];
		channels[i].flags = 0;
	}
	return n;
}

static void
lavender_wifi_attach_iface(const uint8_t mac[6])
{
	if (lavender_wifi_attached) {
		return;
	}
	bzero(&lavender_wifi_net_link, sizeof(lavender_wifi_net_link));
	lavender_wifi_net_link.name = "wcn3990";
	memcpy(lavender_wifi_net_link.address, mac, 6);
	lavender_wifi_net_link.wireless = true;
	lavender_wifi_net_link.up = false;
	lavender_wifi_net_link.transmit = lavender_wifi_net_tx;
	lavender_wifi_net_link.poll = NULL;
	(void)lavender_net_attach(&lavender_wifi_net_link);

	bzero(&lavender_wifi_sta_ops, sizeof(lavender_wifi_sta_ops));
	lavender_wifi_sta_ops.power = lavender_wifi_sta_power;
	lavender_wifi_sta_ops.scan = lavender_wifi_sta_scan;
	lavender_wifi_sta_ops.heard = lavender_wifi_sta_heard;
	lavender_wifi_sta_ops.join = lavender_wifi_sta_join;
	lavender_wifi_sta_ops.leave = lavender_wifi_sta_leave;
	lavender_wifi_sta_ops.ap = NULL;
	lavender_wifi_sta_ops.state = lavender_wifi_sta_state;
	lavender_wifi_sta_ops.channels = lavender_wifi_sta_channels;
	memcpy(lavender_wifi_sta_ops.address, mac, 6);
	lavender_sta_attach(&lavender_wifi_sta_ops);
	lavender_wifi_attached = true;
}

static void
lavender_wifi_attach_early(void)
{
	static const uint8_t fallback_mac[6] = { 0x02, 0x4c, 0x41, 0x56, 0x39, 0x90 };

	if (lavender_wifi_attached) {
		return;
	}
	lavender_wifi_attach_iface(fallback_mac);
	printf("SWEET WLAN: early-attached en0 + Apple80211 station (waiting for WCN3990 radio)\n");
}

static void
lavender_wifi_on_ready(void)
{
	uint8_t mac[6];

	lav_wlan_address(mac);
	lav_wlan_rx_hook = lavender_wifi_rx_cb;
	lav_wlan_link_hook = lavender_wifi_link_cb;
	if (!lavender_wifi_attached) {
		lavender_wifi_attach_iface(mac);
	} else {
		memcpy(lavender_wifi_net_link.address, mac, 6);
		memcpy(lavender_wifi_sta_ops.address, mac, 6);
		lavender_net_set_address(mac);
	}
	lavender_wifi_radio_ready = true;
	printf("SWEET WLAN: WCN3990 radio ready on en0 (MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* Called by the modem thread after AUTH_COMPLETE, only for sweetwlan>=2. */
void
lavender_wlan_after_modem(void)
{
	struct smem_part_hdr *part = NULL;
	uint32_t i, size = 0;

	if (wlan_mode < 2) {
		return;
	}
	printf("SWEET WLAN: F2 SMEM/GLINK probe after modem auth\n");

	smem = ml_io_map_wcomb(SMEM_PA, SMEM_F2_SIZE);
	if (smem == 0) {
		printf("SWEET WLAN: SMEM 2 MiB map failed\n");
		return;
	}
	apcs = ml_io_map(APCS_PA, APCS_SIZE);
	if (apcs == 0) {
		printf("SWEET WLAN: APCS map failed\n");
	}

	/* Power the WCN3990 before the modem's loader needs it. */
	wlan_rails_on();

	wlan_f2_toc((uint8_t *)smem);

	/*
	 * The modem SMEM items (SMP2P 428/435, GLINK 478-480) live in the
	 * APPS<->MODEM partition, not in a GLOBAL one (0712 showed only host
	 * pairs 0/1, 0/2, 0/5, 1/2 and ffff/ffff in this TOC).
	 */
	for (i = 0; i < 20; i++) {
		part = wlan_f2_partition((uint8_t *)smem, SMEM_HOST_APPS,
		    SMEM_HOST_MODEM);
		if (part != NULL && wlan_f2_item(part, ITEM_SMP2P_IN, &size)) {
			break;
		}
		wlan_wait(500);
	}
	if (part == NULL) {
		printf("SWEET WLAN: no APPS/MODEM SMEM partition\n");
		return;
	}
	printf("SWEET WLAN: APPS/MODEM partition off %05x after %u ms\n",
	    (uint32_t)((uint8_t *)part - (uint8_t *)smem), i * 500);
	wlan_f2_items(part);
	wlan_f2_items_cached(part);
	wlan_f2_smp2p(part, ITEM_SMP2P_OUT, "out");
	wlan_f2_smp2p(part, ITEM_SMP2P_IN, "in");
	if (apcs != 0) {
		uint32_t v = wlan_rd(apcs, APCS_IPC_OFF);

		printf("SWEET WLAN: APCS IPC %08x (bit15 modem %u, bit9 adsp "
		    "%u)\n", v, (v >> 15) & 1, (v >> 9) & 1);
	}
	if (wlan_mode < 3) {
		printf("SWEET WLAN: F2 probe done (read only)\n");
		return;
	}

	/*
	 * Android's AP creates the SMP2P out item (428) and answers the modem's
	 * IPA power query; only then does the modem publish slave-kernel READY
	 * (bit 1) in item 435.
	 */
	tcsr = ml_io_map(TCSR_PA, TCSR_SIZE);
	if (tcsr == 0) {
		printf("SWEET WLAN: TCSR hwlock map failed\n");
		return;
	}
	{
		struct smp2p_hdr *in = NULL;
		struct smp2p_hdr *out;
		volatile uint32_t *sk = NULL, *ipa_in = NULL, *ipa_out = NULL;
		uint32_t sk_last = ~0u, ipa_last = ~0u;
		uint32_t i2, osz = sizeof(struct smp2p_hdr) +
		    SMP2P_MAX_ENTRY * sizeof(struct smp2p_entry);
		boolean_t ready = FALSE;

		printf("SWEET WLAN: creating SMP2P out item %u\n",
		    ITEM_SMP2P_OUT);
		out = (struct smp2p_hdr *)wlan_smem_alloc(part, ITEM_SMP2P_OUT,
		    osz);
		if (out == NULL) {
			printf("SWEET WLAN: SMP2P out allocation failed\n");
			return;
		}
		if (out->version == 0) {
			out->magic = SMP2P_MAGIC;
			out->local_pid = 0;
			out->remote_pid = 1;
			out->total = SMP2P_MAX_ENTRY;
			out->valid = 0;
			out->features[0] = SMP2P_SSR_ACK;
			__asm__ volatile("dsb sy" ::: "memory");
			out->version = 1;
			wlan_smp2p_kick();
			printf("SWEET WLAN: SMP2P out created\n");
		} else {
			printf("SWEET WLAN: SMP2P out exists v%u valid %u\n",
			    out->version, out->valid);
		}
		ipa_out = wlan_smp2p_add(out, "ipa", 0);
		printf("SWEET WLAN: SMP2P out ipa entry %s\n", ipa_out != NULL ?
		    "ready" : "missing");

		for (i2 = 0; i2 < 60000; i2++) {
			if (in == NULL) {
				uint32_t sz = 0;

				in = (struct smp2p_hdr *)wlan_f2_item(part,
				    ITEM_SMP2P_IN, &sz);
				if (in != NULL && in->magic != SMP2P_MAGIC) {
					in = NULL;
				}
				if (in != NULL) {
					printf("SWEET WLAN: t=%u ms SMP2P in "
					    "v%u valid %u\n", i2, in->version,
					    in->valid);
				}
			}
			if (in != NULL && sk == NULL) {
				sk = wlan_smp2p_find(in, "slave-kernel");
			}
			if (in != NULL && ipa_in == NULL) {
				ipa_in = wlan_smp2p_find(in, "ipa");
			}
			if (sk != NULL && *sk != sk_last) {
				sk_last = *sk;
				printf("SWEET WLAN: t=%u ms slave-kernel %08x"
				    "%s%s%s\n", i2, sk_last,
				    (sk_last & 1) ? " FATAL" : "",
				    (sk_last & 2) ? " READY" : "",
				    (sk_last & 4) ? " HANDOVER" : "");
				if ((sk_last & 2) && !ready) {
					ready = TRUE;
					printf("SWEET WLAN: modem READY\n");
				}
				if (sk_last & 1) {
					break;
				}
			}
			if (ipa_in != NULL && ipa_out != NULL &&
			    *ipa_in != ipa_last) {
				uint32_t v = *ipa_in;

				if ((v & 1) && (ipa_last == ~0u ||
				    !(ipa_last & 1))) {
					*ipa_out = 1;
					wlan_smp2p_kick();
					printf("SWEET WLAN: t=%u ms answered IPA "
					    "query %08x\n", i2, v);
				}
				ipa_last = v;
			}
			if (ready) {
				break;
			}
			wlan_wait(1);
		}
		printf("SWEET WLAN: SMP2P watch done, slave-kernel %08x %s\n",
		    sk_last, ready ? "READY" : "not ready");
		if (ready) {
			/*
			 * 0731: Pre-cache WLANMDSP.MBN before opening GLINK/TFTP so the
			 * first RRQ replies with OACK in ~1 ms instead of stalling 2.5 s
			 * on eMMC FAT reads and missing the modem's 1000 ms timeout.
			 */
			wlan_tftp_precache("WLANMDSP.MBN");
			if (wlan_glink_start(part)) {
				if (wlan_mode >= 4) {
					lav_wlan_ready_hook = lavender_wifi_on_ready;
					printf("SWEET WLAN: entering radio + en0 event loop (sweetwlan=%u)\n",
					    wlan_mode);
					for (i2 = 0; ; i2++) {
						g_ms = i2;
						if (sk != NULL && (*sk & 1u) != 0) {
							uint32_t rsz = 0;
							struct smem_part_hdr *gpart = wlan_f2_partition((uint8_t *)smem, 0xfffeu, 0xfffeu);
							const uint8_t *rstr = (const uint8_t *)wlan_f2_item(part, 421, &rsz);
							if (rstr == NULL) {
								rstr = (const uint8_t *)wlan_f2_item_cached(part, 421, &rsz);
							}
							if (rstr == NULL && gpart != NULL) {
								rstr = (const uint8_t *)wlan_f2_item(gpart, 421, &rsz);
							}
							if (rstr == NULL && gpart != NULL) {
								rstr = (const uint8_t *)wlan_f2_item_cached(gpart, 421, &rsz);
							}
							const uint32_t *ltoc = (const uint32_t *)((const uint8_t *)smem + 0xd0u + 421u * 16u);
							uint32_t l_alloc = ltoc[0], l_off = ltoc[1], l_sz = ltoc[2];
							if (rstr == NULL && l_alloc != 0 && l_sz > 0 &&
							    l_off < SMEM_F2_SIZE && l_off + l_sz <= SMEM_F2_SIZE) {
								rstr = (const uint8_t *)smem + l_off;
								rsz = l_sz;
							}
							if (rstr != NULL && rsz > 0) {
								char rbuf[161];
								uint32_t rn = rsz < 160 ? rsz : 160;
								for (uint32_t ri = 0; ri < rn; ri++) {
									uint8_t c = rstr[ri];
									rbuf[ri] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
								}
								rbuf[rn] = 0;
								printf("SWEET WLAN: SSR reason (item 421, %u B): %s\n", rsz, rbuf);
							} else {
								printf("SWEET WLAN: SSR reason item 421 not found (gpart=%d free %x/%x ltoc %u/%x/%u)\n",
								    gpart != NULL,
								    gpart != NULL ? gpart->free_uncached : 0,
								    gpart != NULL ? gpart->free_cached : 0,
								    l_alloc, l_off, l_sz);
							}
							printf("SWEET WLAN: SSR FATAL (slave-kernel %08x), dropping en0\n",
							    *sk);
							lavender_wifi_radio_ready = false;
							lavender_net_link_state(false);
							lavender_sta_lost(ENETDOWN);
							break;
						}
						wlan_glink_poll(i2);
						if (wf.state == WS_FAILED) {
							break;
						}
						uint32_t act = wlan_radio_poll(i2);
						if (act == 0) {
							if (wlan_tftp_active()) {
								uint32_t prev = g_rx_msgs + g_tx_msgs;
								for (int k = 0; k < 20 && wlan_tftp_active(); k++) {
									wlan_glink_poll(i2);
									if (g_rx_msgs + g_tx_msgs != prev) {
										prev = g_rx_msgs + g_tx_msgs;
										k = 0;
									} else {
										delay(50);
									}
								}
							} else {
								wlan_wait(1);
							}
						}
					}
				} else {
					for (i2 = 0; i2 < 240000; i2++) {
						g_ms = i2;
						wlan_glink_poll(i2);
						if (wf.fw_ready || wf.state == WS_FAILED) {
							break;
						}
						wlan_wait(1);
					}
				}
				printf("SWEET WLAN: glink summary rx %u tx %u "
				    "chan %s intents %u, qrtr node %x hello %u "
				    "wlfw %u\n", g_rx_msgs, g_tx_msgs,
				    wlan_chan_up() ? "UP" : "down", g_ri_count,
				    q_modem_node, q_hello_rx, q_wlfw_seen);
			}
		}
	}
	printf("SWEET WLAN: F2 probe done\n");
}

static void
lavender_wlan_thread(__unused void *arg, __unused wait_result_t wr_)
{
	uint32_t delay_s = 25;

	(void)PE_parse_boot_argn("sweetwlandelay", &delay_s, sizeof(delay_s));
	if (delay_s > 300) {
		delay_s = 300;
	}
	if (wlan_mode >= 2) {
		/*
		 * 0729/0730: Wait sweetwlandelay (default 6 s, capped to 10 s) so
		 * AppleKeyStore / MiniIONetworkStack finishes publishing before we
		 * attach en0 + IO80211Controller (still beating wifid at ~12 s).
		 */
		if (wlan_mode >= 4) {
			/*
			 * 0739: Pre-reserve the contiguous WCOMB DMA pool asynchronously
			 * on this thread right at boot (~t=22 s) before launchd/SpringBoard
			 * fragment RAM, without ever blocking santoni_sdhci_init/mountroot.
			 */
			(void)wlan_pool_ensure();
			uint32_t attach_wait = delay_s > 10 ? 10 : delay_s;
			if (attach_wait > 0) {
				wlan_wait(attach_wait * 1000);
			}
			lavender_wifi_attach_early();
		}
		/*
		 * 0760: the RPM/AOSS does not tolerate the IPC kick before the
		 * modem authenticates (0759 panicked at t=75 with an
		 * implementation-specific platform error; 0758 kicked at t=133,
		 * after auth, and was fine). All RPM work now happens in
		 * lavender_wlan_after_modem(), right after AUTH_COMPLETE.
		 */
		printf("SWEET WLAN: F2 probe waits for the modem auth\n");
		return;
	}
	printf("SWEET WLAN: F0b platform probe in %u s\n", delay_s);
	wlan_wait(delay_s * 1000);

	gcc = ml_io_map(GCC_PA, GCC_SIZE);
	if (gcc == 0) {
		printf("SWEET WLAN: GCC map failed\n");
		return;
	}
	wlan_gcc();

	smmu = ml_io_map(ANOC2_PA, ANOC2_SIZE);
	if (smmu == 0) {
		printf("SWEET WLAN: ANOC2 SMMU map failed\n");
	} else {
		wlan_smmu();
	}

	smem = ml_io_map(SMEM_PA, SMEM_SIZE);
	if (smem == 0) {
		printf("SWEET WLAN: SMEM map failed\n");
	} else {
		wlan_announce("dump the SMEM header");
		wlan_region("SMEM", smem, SMEM_SIZE);
	}

	msa = ml_io_map(MSA_PA, MSA_SIZE);
	if (msa == 0) {
		printf("SWEET WLAN: MSA map failed\n");
	} else {
		wlan_announce("dump the WLAN MSA carve-out");
		wlan_region("MSA", msa, MSA_SIZE);
	}
	printf("SWEET WLAN: F0b probe done\n");
}

int
lavender_wlan_probe(void)
{
	static int started;
	uint32_t on = 0;
	thread_t thread;

	if (started ||
	    !PE_parse_boot_argn("sweetwlan", &on, sizeof(on)) || on == 0) {
		return 0;
	}
	started = 1;
	wlan_mode = on;
	if (kernel_thread_start(lavender_wlan_thread, NULL, &thread) ==
	    KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	return 0;
}

#else /* !ARM64_BOARD_CONFIG_LAVENDER */

int lavender_wlan_probe(void);
void lavender_wlan_after_modem(void);
int
lavender_wlan_probe(void)
{
	return 0;
}

void
lavender_wlan_after_modem(void)
{
}

#endif
