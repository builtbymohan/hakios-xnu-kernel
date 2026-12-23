/*
 * AudioReach / SPF playback over GPR ("adsp_apps") for boards without APR (SM8635 / cliffs).
 * Included directly from drivers/board/adsp.c after gpr_input() / gpr_send_wait().
 *
 * Boot-args:
 *   gpr_sound=0  default: only run APM_CMD_GET_SPF_STATE probe
 *   gpr_sound=1  vote PRM LPASS_CORE + clock, map SMMU, open WR_SH_MEM_EP -> TDM_SINK,
 *                PREPARE + START, check AW88261 PLL lock (no sound played)
 *   gpr_sound=2  same + prepare/start AW88261 from fw/aw882xx_acf.bin and play a soft
 *                2-second 440 Hz chime, then stop cleanly
 *   gpr_sound=3  same + register /dev/darwin-audio sink for live Darwin playback
 *
 * Optional tuning boot-args (for bring-up):
 *   gpr_clk=0xXXX    override PRM clock ID (default: probe 0x200, 0x206, 0x550, 0x307)
 *   gpr_lpaif=N      override TDM lpaif_type (default 3 = LPAIF_VA)
 *   gpr_intf=N       override TDM intf_idx (default 0; this DSP rejects 2)
 *   gpr_sync=N       override TDM sync_mode (default 0 = SHORT; 1 = LONG)
 *   gpr_slots=N      override TDM nslots_per_frame (default 4)
 *   gpr_slot_mask=N  override TDM active slot mask (default 0x3)
 *   gpr_lane=N       override TDM lane mask (default 2 = SD1, stock Forte ACDB)
 *   gpr_rate=N       override sample rate Hz (default 96000)
 *   gpr_lpi=1        program lpi_pinctrl@6e80000 pins 0..3 to func2, 8 mA (after LPASS_CORE vote)
 *   gpr_below=N      amp attenuation in eighths of a dB below Android's level (default 144 = -18 dB)
 *   gpr_keep=1       leave graph running after gpr_sound=1/2 for inspection
 */

#ifndef _DARWIN_GPR_AUDIO_H_
#define _DARWIN_GPR_AUDIO_H_

#include "smmu.h"

extern lck_mtx_t darwin_smmu_lock;

/* ---- AudioReach / PRM constants (verified against Linux audioreach.h & Forte_acdb_cal.acdb) ---- */
#define GA_GPR_PORT_APM                 0x00000001u
#define GA_GPR_PORT_PRM                 0x00000002u

#define GA_APM_CMD_GRAPH_OPEN           0x01001000u
#define GA_APM_CMD_GRAPH_PREPARE        0x01001001u
#define GA_APM_CMD_GRAPH_START          0x01001002u
#define GA_APM_CMD_GRAPH_STOP           0x01001003u
#define GA_APM_CMD_GRAPH_CLOSE          0x01001004u
#define GA_APM_CMD_SET_CFG              0x01001006u
#define GA_APM_CMD_SHARED_MEM_MAP       0x0100100Cu
#define GA_APM_CMD_SHARED_MEM_UNMAP     0x0100100Du
#define GA_APM_RSP_SHARED_MEM_MAP       0x02001001u

#define GA_PRM_CMD_REQUEST_HW_RSC       0x0100100Fu
#define GA_PRM_CMD_RELEASE_HW_RSC       0x01001010u
#define GA_PRM_RSP_REQUEST_HW_RSC       0x02001002u
#define GA_PRM_RSP_RELEASE_HW_RSC       0x02001003u
#define GA_PARAM_RSC_AUDIO_HW_CLK       0x0800102Cu
#define GA_PARAM_RSC_HW_CORE            0x08001032u

#define GA_CMD_WR_DATA_BUF_V2           0x0400100Au
#define GA_RSP_WR_DATA_BUF_DONE_V2      0x05001004u

#define GA_MOD_WR_SH_MEM_EP             0x07001000u
#define GA_MOD_PCM_CNV                  0x07001003u
#define GA_MOD_TDM_SINK                 0x0700100Eu
#define GA_MEDIA_FMT_PCM                0x09001000u

#define GA_SG_PARAM_CFG                 0x08001001u
#define GA_SG_PARAM_LIST                0x08001005u
#define GA_CONT_PARAM_CFG               0x08001000u
#define GA_MOD_PARAM_LIST               0x08001002u
#define GA_MOD_PARAM_PROP               0x08001003u
#define GA_MOD_PARAM_CONN               0x08001004u
#define GA_PARAM_MEDIA_FORMAT           0x0800100Cu
#define GA_PARAM_PCM_OUTPUT_FMT         0x08001008u
#define GA_PARAM_HW_EP_MF_CFG           0x08001017u
#define GA_PARAM_HW_EP_FRAME_SZ_FACTOR  0x08001018u
#define GA_PARAM_TDM_INTF_CFG_ALT       0x0800101Au
#define GA_PARAM_TDM_INTF_CFG           0x0800101Bu
#define GA_PARAM_TDM_LANE_CFG           0x0800106Au

#define GA_SG1                          0x4001u
#define GA_SG2                          0x4002u
#define GA_CT1                          0x4101u
#define GA_CT2                          0x4102u
#define GA_M_EP                         0x4201u
#define GA_M_CNV                        0x4202u
#define GA_M_TDM                        0x4203u

#define GA_IOVA_BASE                    0x10000000ull
#define GA_DMA_BYTES                    (64u * 1024u)
#define GA_CMD_OFFSET                   0xC000u         /* 48..64 KB: out-of-band APM command payloads */
#define GA_AUDIO_PTE                    (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define GA_LPI_PINCTRL_PHYS             0x06e80000u
#define GA_LPI_PINCTRL_SIZE             0x10000u

/* Live sink ring: 48 kHz 16-bit stereo frames (4 bytes/frame) */
#define GA_RING_FRAMES                  (48000u / 2u)   /* 500 ms */
#define GA_PERIOD_MS                    10u

static struct {
	bool active;
	bool graph_open;
	bool graph_started;
	bool mem_mapped;
	bool smmu_on;
	bool va_clk_active;
	uint32_t mem_map_handle;
	uint32_t clk_id_active;
	uint32_t rate;
	uint32_t nslots;
	uint32_t slot_mask;
	uint32_t lane_mask;
	uint32_t lpaif_type;
	uint32_t intf_idx;
	uint32_t sync_mode;
	uint32_t below;
	uint32_t token_seq;

	/* SMMU state */
	vm_offset_t smmu_base, smmu_second, smmu_cb;
	vm_offset_t tlmm_base, lpi_base;
	vm_offset_t tables;
	vm_offset_t dma_buf;
	uint32_t match, context, old_smr, old_s2cr, old_sctlr;
	uint32_t page, pages;
	uint64_t iova_msw;

	/* Live playback ring */
	int16_t ring[GA_RING_FRAMES * 2];
	volatile uint32_t r_head;
	volatile uint32_t r_tail;
	volatile uint64_t sink_writes;
	uint32_t sink_dropped;
	bool amps_running;
	uint32_t last_vol_gen;
	uint32_t cur_below;
	bool cur_muted;
} ga;

/* ---- tiny packet builder ----------------------------------------------------------------------- */

struct ga_buf {
	uint8_t *p;
	uint32_t pos;
	uint32_t cap;
};

static inline void
ga_w32(struct ga_buf *b, uint32_t v)
{
	if (b->pos + 4 <= b->cap) {
		memcpy(b->p + b->pos, &v, 4);
	}
	b->pos += 4;
}

static inline void
ga_w16(struct ga_buf *b, uint16_t v)
{
	if (b->pos + 2 <= b->cap) {
		memcpy(b->p + b->pos, &v, 2);
	}
	b->pos += 2;
}

static inline void
ga_w8(struct ga_buf *b, uint8_t v)
{
	if (b->pos + 1 <= b->cap) {
		b->p[b->pos] = v;
	}
	b->pos += 1;
}

static inline void
ga_pad8(struct ga_buf *b)
{
	while (b->pos & 7u) {
		ga_w8(b, 0);
	}
}

static inline void
ga_phdr(struct ga_buf *b, uint32_t iid, uint32_t pid, uint32_t sz)
{
	ga_w32(b, iid);
	ga_w32(b, pid);
	ga_w32(b, sz);
	ga_w32(b, 0);
}

static bool
ga_apm_cmd(const char *label, uint32_t dst_port, uint32_t opcode, const void *payload, uint32_t plen, uint32_t *status_out)
{
	uint8_t pkt[128];
	struct ga_buf b = { pkt, 0, sizeof(pkt) };
	bool oob = (16u + plen > 100u);

	if (oob) {
		if (!ga.mem_mapped || GA_CMD_OFFSET + plen > GA_DMA_BYTES) {
			tell("adsp: gpr: %s needs OOB (%u bytes) but mem not mapped\n", label, plen);
			return false;
		}
		memcpy((uint8_t *)(ga.dma_buf + GA_CMD_OFFSET), payload, plen);
		darwin_cache_flush(ga.dma_buf + GA_CMD_OFFSET, ga.dma_buf + GA_CMD_OFFSET + plen);
		/* apm_cmd_header (16 bytes, out-of-band in mapped DMA buffer) */
		ga_w32(&b, (uint32_t)(GA_IOVA_BASE + GA_CMD_OFFSET));
		ga_w32(&b, (uint32_t)ga.iova_msw);
		ga_w32(&b, ga.mem_map_handle);
		ga_w32(&b, plen);
	} else {
		/* apm_cmd_header (16 bytes, inline; DSP intents are 0x80 = 128 B max) */
		ga_w32(&b, 0);
		ga_w32(&b, 0);
		ga_w32(&b, 0);
		ga_w32(&b, plen);
		if (plen > 0 && payload != NULL) {
			memcpy(b.p + b.pos, payload, plen);
			b.pos += plen;
		}
	}
	uint32_t tok = ++ga.token_seq;
	if (!gpr_send_wait(dst_port, tok, opcode, b.p, b.pos, 1500)) {
		tell("adsp: gpr: %s: TIMEOUT (dst %#x op %#x %s)\n", label, dst_port, opcode, oob ? "oob" : "inl");
		return false;
	}
	/* GPR_BASIC_RSP_RESULT (0x02001005): w0 = opcode, w1 = status
	 * PRM_RSP_REQUEST/RELEASE (0x02001002/0x02001003): w0 = param_id, w1 = status (len=8) */
	uint32_t st = (gpr_state.opcode == GPR_BASIC_RSP_RESULT ||
	    ((gpr_state.opcode == GA_PRM_RSP_REQUEST_HW_RSC || gpr_state.opcode == GA_PRM_RSP_RELEASE_HW_RSC) &&
	    gpr_state.length >= 8)) ? gpr_state.words[1] : gpr_state.words[0];
	if (status_out != NULL) {
		*status_out = st;
	}
	tell("adsp: gpr: %s: rsp %#x len %u status %#x\n", label, gpr_state.opcode, gpr_state.length, st);
	return st == 0;
}

static bool
ga_sg_list(const char *label, uint32_t opcode)
{
	uint8_t pl[32];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	ga_phdr(&b, 1u, GA_SG_PARAM_LIST, 12u);
	ga_w32(&b, 2u);
	ga_w32(&b, GA_SG1);
	ga_w32(&b, GA_SG2);
	ga_pad8(&b);
	return ga_apm_cmd(label, GA_GPR_PORT_APM, opcode, b.p, b.pos, NULL);
}

/* ---- PRM votes --------------------------------------------------------------------------------- */

static bool
ga_prm_core(bool enable)
{
	uint8_t pl[24];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	ga_phdr(&b, GA_GPR_PORT_PRM, GA_PARAM_RSC_HW_CORE, 4u);
	ga_w32(&b, 1u); /* Q6PRM_HW_CORE_ID_LPASS */
	return ga_apm_cmd(enable ? "PRM_LPASS_ON" : "PRM_LPASS_OFF", GA_GPR_PORT_PRM,
	    enable ? GA_PRM_CMD_REQUEST_HW_RSC : GA_PRM_CMD_RELEASE_HW_RSC, b.p, b.pos, NULL);
}

static bool
ga_prm_clk_req(uint32_t clk_id, uint32_t freq, uint32_t attr, uint32_t *status_out)
{
	uint8_t pl[40];
	struct ga_buf b = { pl, 0, sizeof(pl) };
	char label[40];

	snprintf(label, sizeof(label), "PRM_CLK(%#x,%u)", clk_id, freq);
	ga_phdr(&b, GA_GPR_PORT_PRM, GA_PARAM_RSC_AUDIO_HW_CLK, 20u);
	ga_w32(&b, 1u);
	ga_w32(&b, clk_id);
	ga_w32(&b, freq);
	ga_w32(&b, attr);
	ga_w32(&b, 0u); /* root default */
	return ga_apm_cmd(label, GA_GPR_PORT_PRM, GA_PRM_CMD_REQUEST_HW_RSC, b.p, b.pos, status_out);
}

static void
ga_prm_clk_rel(uint32_t clk_id)
{
	uint8_t pl[28];
	struct ga_buf b = { pl, 0, sizeof(pl) };
	char label[32];

	snprintf(label, sizeof(label), "PRM_REL(%#x)", clk_id);
	ga_phdr(&b, GA_GPR_PORT_PRM, GA_PARAM_RSC_AUDIO_HW_CLK, 8u);
	ga_w32(&b, 1u);
	ga_w32(&b, clk_id);
	(void)ga_apm_cmd(label, GA_GPR_PORT_PRM, GA_PRM_CMD_RELEASE_HW_RSC, b.p, b.pos, NULL);
}

/* ---- TLMM & LPI pinctrl inspection / mux ------------------------------------------------------- */

/* Verified from chenfeng Android DT (quin_mi2s_pinctrl -> lpi_tdm1_*_active):
 *   sck = lpi gpio6 (func2, 8mA, bias-disable, output-high)
 *   ws  = lpi gpio7 (func2, 8mA, bias-disable, output-high)
 *   sd0 = lpi gpio8 (func2, 8mA, bias-disable, output-high)
 *   sd1 = lpi gpio9 (func2, 8mA, bias-pull-down, output-high)
 */
static const unsigned ga_lpi_pins[4] = { 6u, 7u, 8u, 9u };

static uint32_t
ga_count_pin_edges(vm_offset_t lpi_base, unsigned pin)
{
	uint32_t addr = 0x1000u * pin + 4u;
	uint32_t last = rd(lpi_base + addr) & 1u;
	uint32_t edges = 0;

	for (unsigned i = 0; i < 4000u; i++) {
		uint32_t cur = rd(lpi_base + addr) & 1u;
		if (cur != last) {
			edges++;
			last = cur;
		}
	}
	return edges;
}

static void
ga_check_tdm_edges(const char *tag)
{
	if (ga.lpi_base == 0) {
		ga.lpi_base = ml_io_map(GA_LPI_PINCTRL_PHYS, GA_LPI_PINCTRL_SIZE);
	}
	uint32_t e6 = ga_count_pin_edges(ga.lpi_base, ga_lpi_pins[0]);
	uint32_t e7 = ga_count_pin_edges(ga.lpi_base, ga_lpi_pins[1]);
	uint32_t e8 = ga_count_pin_edges(ga.lpi_base, ga_lpi_pins[2]);
	uint32_t e9 = ga_count_pin_edges(ga.lpi_base, ga_lpi_pins[3]);
	uint32_t e0 = ga_count_pin_edges(ga.lpi_base, 0u);
	uint32_t e1 = ga_count_pin_edges(ga.lpi_base, 1u);

	tell("adsp: gpr: edges (%s): g6(sck)=%u g7(ws)=%u g8(sd0)=%u g9(sd1)=%u (g0=%u g1=%u)\n",
	    tag, e6, e7, e8, e9, e0, e1);
}

static void
ga_inspect_pins(bool write_lpi)
{
	/* NOTE: NEVER read APSS tlmm (0x0f100000) for LPI pin numbers 6..9 — on SM8635 (cliffs),
	 * tlmm gpio6..9 are separate SoC pads (possibly TZ/XPU-reserved). Only access LPI pinctrl
	 * (0x06e80000) AFTER PRM_LPASS_ON succeeds. */
	if (ga.lpi_base == 0) {
		ga.lpi_base = ml_io_map(GA_LPI_PINCTRL_PHYS, GA_LPI_PINCTRL_SIZE);
	}
	for (unsigned i = 0; i < 4; i++) {
		unsigned pin = ga_lpi_pins[i];
		tell("adsp: gpr: -> read lpi gpio%u (off %#x)\n", pin, 0x1000u * pin);
		sleep_ms(100);
		uint32_t cfg = rd(ga.lpi_base + 0x1000u * pin);
		uint32_t val = rd(ga.lpi_base + 0x1000u * pin + 4u);
		tell("adsp: gpr: lpi gpio%u: cfg=%#x val=%#x (func=%u drive=%umA pull=%u oe=%u)\n",
		    pin, cfg, val, (cfg >> 2) & 15u, (((cfg >> 6) & 7u) + 1u) * 2u, cfg & 3u, (cfg >> 9) & 1u);
		if (write_lpi) {
			/* lpi_tdm1_*_active: func2, 8 mA (drive=3), pull=0 (sd1: pull=1), output-high */
			uint32_t pull = (pin == 9u) ? 1u : 0u;
			uint32_t ncfg = (cfg & ~0x3ffu) | pull | (2u << 2) | (3u << 6);
			wr(ga.lpi_base + 0x1000u * pin, ncfg);
			wr(ga.lpi_base + 0x1000u * pin + 4u, 2u);
			tell("adsp: gpr: lpi gpio%u -> cfg=%#x val=%#x\n",
			    pin, rd(ga.lpi_base + 0x1000u * pin), rd(ga.lpi_base + 0x1000u * pin + 4u));
		}
	}
}

/* ---- apps_smmu Stage-1 mapping for AUDIO_STREAM (0x1001/0x80) ---------------------------------- */

static void
ga_smmu_faults(void)
{
	if (!ga.smmu_on) {
		return;
	}
	uint32_t fsr = rd(ga.smmu_cb + SMMU_CB_FSR);
	uint32_t gfsr = rd(ga.smmu_base + SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) == 0 && gfsr == 0) {
		tell("adsp: gpr: smmu cb%u clean (fsr=%#x sgfsr=0)\n", ga.context, fsr);
	} else {
		uint64_t far = (uint64_t)rd(ga.smmu_cb + SMMU_CB_FAR + 4) << 32 | rd(ga.smmu_cb + SMMU_CB_FAR);
		tell("adsp: gpr: SMMU FAULT cb%u fsr=%#x far=%#llx fsynr0=%#x sgfsr=%#x sgfsynr1=%#x\n",
		    ga.context, fsr, far, rd(ga.smmu_cb + SMMU_CB_FSYNR0), gfsr, rd(ga.smmu_base + SMMU_SGFSYNR1));
	}
}

static bool
ga_smmu_up(void)
{
	const struct darwin_board *bd = darwin_board();
	uint32_t smmu_phys = bd->smmu.apps;
	uint32_t sid = bd->smmu.audio_stream[0];
	uint32_t mask = bd->smmu.audio_stream[1];
	bool used[256] = { false };

	if (smmu_phys == 0 || sid == 0) {
		tell("adsp: gpr: no smmu.apps / audio_stream in board dt\n");
		return false;
	}
	if (ga.dma_buf == 0 && kmem_alloc(kernel_map, &ga.dma_buf, GA_DMA_BYTES,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		tell("adsp: gpr: kmem_alloc dma_buf failed\n");
		return false;
	}
	ga.iova_msw = (uint64_t)(sid & 0xfu);

	lck_mtx_lock(&darwin_smmu_lock);
	ga.smmu_base = ml_io_map(smmu_phys, 0x2000);
	uint32_t idr0 = rd(ga.smmu_base + SMMU_IDR0);
	uint32_t idr1 = rd(ga.smmu_base + SMMU_IDR1);
	uint32_t matches = idr0 & 0xffu;
	uint32_t contexts = idr1 & 0xffu;
	ga.page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	ga.pages = 2u << ((idr1 >> 28) & 7u);
	ga.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(ga.smmu_base + SMMU_SMR(n));
		uint32_t s2cr = rd(ga.smmu_base + SMMU_S2CR(n));
		if (smr >> 31) {
			used[s2cr & 0xffu] = true;
			if ((((smr & 0x7fffu) ^ sid) & ~((smr >> 16) & 0x7fffu)) == 0) {
				tell("adsp: gpr: smmu match %u already covers sid %#x (smr=%#x s2cr=%#x)\n", n, sid, smr, s2cr);
				lck_mtx_unlock(&darwin_smmu_lock);
				return false;
			}
		} else if (ga.match == ~0u) {
			ga.match = n;
			ga.old_smr = smr;
			ga.old_s2cr = s2cr;
		}
	}
	for (ga.context = 0; ga.context < contexts && used[ga.context]; ga.context++) {
	}
	if (ga.match == ~0u || ga.context >= contexts) {
		tell("adsp: gpr: no free smmu match/context\n");
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	ga.smmu_second = ml_io_map(smmu_phys + ga.page, 0x1000);
	ga.smmu_cb = ml_io_map(smmu_phys + (ga.pages + ga.context) * ga.page, 0x1000);
	ga.old_sctlr = rd(ga.smmu_cb + SMMU_CB_SCTLR);
	if (ga.old_sctlr & 1u) {
		tell("adsp: gpr: smmu cb%u unexpectedly enabled\n", ga.context);
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	if (ga.tables == 0 && kmem_alloc(kernel_map, &ga.tables, 3 * 4096,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	uint64_t *root = (uint64_t *)ga.tables;
	uint64_t *l2 = (uint64_t *)(ga.tables + 4096);
	uint64_t *l3 = (uint64_t *)(ga.tables + 8192);
	root[(GA_IOVA_BASE >> 30) & 0x1ffu] = kvtophys((vm_offset_t)l2) | 3ull;
	l2[(GA_IOVA_BASE >> 21) & 0x1ffu] = kvtophys((vm_offset_t)l3) | 3ull;
	for (unsigned pg = 0; pg < GA_DMA_BYTES / 4096u; pg++) {
		l3[((GA_IOVA_BASE >> 12) & 0x1ffu) + pg] = kvtophys(ga.dma_buf + 4096u * pg) | GA_AUDIO_PTE;
	}
	darwin_cache_flush(ga.tables, ga.tables + 3 * 4096);
	uint64_t ttbr = kvtophys(ga.tables) | ((uint64_t)ga.context << 48);
	wr(ga.smmu_cb + SMMU_CB_SCTLR, 0);
	wr(ga.smmu_second + SMMU_CBA2R(ga.context), SMMU_CBA2R_64_BIT);
	wr(ga.smmu_second + SMMU_CBAR(ga.context), SMMU_CBAR_STAGE_1);
	wr(ga.smmu_cb + SMMU_CB_TCR2, SMMU_TCR2);
	wr(ga.smmu_cb + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(ga.smmu_cb + SMMU_CB_TTBR0, (uint32_t)ttbr);
	wr(ga.smmu_cb + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr >> 32));
	wr(ga.smmu_cb + SMMU_CB_TTBR1, 0);
	wr(ga.smmu_cb + SMMU_CB_TTBR1 + 4, 0);
	wr(ga.smmu_cb + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(ga.smmu_cb + SMMU_CB_MAIR1, 0);
	wr(ga.smmu_cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(ga.smmu_cb + SMMU_CB_TLBIASID, ga.context);
	wr(ga.smmu_cb + SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; (rd(ga.smmu_cb + SMMU_CB_TLBSTATUS) & 1u) && ms < 100; ms++) {
		sleep_ms(1);
	}
	wr(ga.smmu_cb + SMMU_CB_SCTLR, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12));
	wr(ga.smmu_base + SMMU_S2CR(ga.match), ga.context);
	wr(ga.smmu_base + SMMU_SMR(ga.match), (1u << 31) | (mask << 16) | sid);
	ga.smmu_on = true;
	lck_mtx_unlock(&darwin_smmu_lock);
	tell("adsp: gpr: smmu sid=%#x/%#x -> match %u cb%u iova=%#llx (msw=%llu) size=%u\n",
	    sid, mask, ga.match, ga.context, GA_IOVA_BASE, ga.iova_msw, GA_DMA_BYTES);
	return true;
}

static void
ga_smmu_down(void)
{
	if (!ga.smmu_on) {
		return;
	}
	ga_smmu_faults();
	lck_mtx_lock(&darwin_smmu_lock);
	wr(ga.smmu_base + SMMU_SMR(ga.match), ga.old_smr);
	wr(ga.smmu_base + SMMU_S2CR(ga.match), ga.old_s2cr);
	wr(ga.smmu_cb + SMMU_CB_SCTLR, ga.old_sctlr);
	ga.smmu_on = false;
	lck_mtx_unlock(&darwin_smmu_lock);
}

/* ---- APM memory map + graph open/cfg ----------------------------------------------------------- */

static bool
ga_mem_map(void)
{
	uint8_t pl[20];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	ga_w16(&b, 3u); /* APM_MEMORY_MAP_SHMEM8_4K_POOL */
	ga_w16(&b, 1u);
	ga_w32(&b, 0u);
	ga_w32(&b, (uint32_t)GA_IOVA_BASE);
	ga_w32(&b, (uint32_t)ga.iova_msw);
	ga_w32(&b, GA_DMA_BYTES);
	if (!gpr_send_wait(GA_GPR_PORT_APM, ++ga.token_seq, GA_APM_CMD_SHARED_MEM_MAP, b.p, b.pos, 1500)) {
		tell("adsp: gpr: SHARED_MEM_MAP TIMEOUT\n");
		return false;
	}
	if (gpr_state.opcode != GA_APM_RSP_SHARED_MEM_MAP || gpr_state.words[0] == 0) {
		tell("adsp: gpr: SHARED_MEM_MAP failed op=%#x w0=%#x w1=%#x\n",
		    gpr_state.opcode, gpr_state.words[0], gpr_state.words[1]);
		return false;
	}
	ga.mem_map_handle = gpr_state.words[0];
	ga.mem_mapped = true;
	tell("adsp: gpr: SHARED_MEM_MAP handle=%#x\n", ga.mem_map_handle);
	return true;
}

static bool
ga_graph_open(void)
{
	/* WR_SH_MEM_EP -> PCM_CNV -> TDM_SINK (480 bytes payload) */
	uint8_t pl[520];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	/* 1. Sub-graph config (2 sub-graphs, 3 props each) */
	ga_phdr(&b, 1u, GA_SG_PARAM_CFG, 92u);
	ga_w32(&b, 2u);
	ga_w32(&b, GA_SG1); ga_w32(&b, 3u);
	ga_w32(&b, 0x0800100Eu); ga_w32(&b, 4u); ga_w32(&b, 2u); /* perf: LOW_LATENCY */
	ga_w32(&b, 0x0800100Fu); ga_w32(&b, 4u); ga_w32(&b, 2u); /* dir: RX (playback) */
	ga_w32(&b, 0x08001010u); ga_w32(&b, 4u); ga_w32(&b, 1u); /* scenario: AUDIO_PLAYBACK */
	ga_w32(&b, GA_SG2); ga_w32(&b, 3u);
	ga_w32(&b, 0x0800100Eu); ga_w32(&b, 4u); ga_w32(&b, 2u);
	ga_w32(&b, 0x0800100Fu); ga_w32(&b, 4u); ga_w32(&b, 2u);
	ga_w32(&b, 0x08001010u); ga_w32(&b, 4u); ga_w32(&b, 1u);
	ga_pad8(&b);

	/* 2. Container config (2 containers, 4 props each) */
	ga_phdr(&b, 1u, GA_CONT_PARAM_CFG, 124u);
	ga_w32(&b, 2u);
	ga_w32(&b, GA_CT1); ga_w32(&b, 4u);
	ga_w32(&b, 0x08001011u); ga_w32(&b, 8u); ga_w32(&b, 1u); ga_w32(&b, 0x0B001001u); /* cap: PP */
	ga_w32(&b, 0x08001012u); ga_w32(&b, 4u); ga_w32(&b, 1u); /* pos: STREAM */
	ga_w32(&b, 0x08001013u); ga_w32(&b, 4u); ga_w32(&b, 4096u); /* stack */
	ga_w32(&b, 0x08001014u); ga_w32(&b, 4u); ga_w32(&b, 2u); /* proc domain: ADSP */
	ga_w32(&b, GA_CT2); ga_w32(&b, 4u);
	ga_w32(&b, 0x08001011u); ga_w32(&b, 8u); ga_w32(&b, 1u); ga_w32(&b, 0x0B001001u);
	ga_w32(&b, 0x08001012u); ga_w32(&b, 4u); ga_w32(&b, 4u); /* pos: GLOBAL_DEVICE */
	ga_w32(&b, 0x08001013u); ga_w32(&b, 4u); ga_w32(&b, 4096u);
	ga_w32(&b, 0x08001014u); ga_w32(&b, 4u); ga_w32(&b, 2u);
	ga_pad8(&b);

	/* 3. Module list: WR_SH_MEM_EP + PCM_CNV in stream SG, TDM_SINK in device SG */
	ga_phdr(&b, 1u, GA_MOD_PARAM_LIST, 52u);
	ga_w32(&b, 2u);
	ga_w32(&b, GA_SG1); ga_w32(&b, GA_CT1); ga_w32(&b, 2u);
	ga_w32(&b, GA_MOD_WR_SH_MEM_EP); ga_w32(&b, GA_M_EP);
	ga_w32(&b, GA_MOD_PCM_CNV); ga_w32(&b, GA_M_CNV);
	ga_w32(&b, GA_SG2); ga_w32(&b, GA_CT2); ga_w32(&b, 1u);
	ga_w32(&b, GA_MOD_TDM_SINK); ga_w32(&b, GA_M_TDM);
	ga_pad8(&b);

	/* 4. Module properties (port info) */
	ga_phdr(&b, 1u, GA_MOD_PARAM_PROP, 76u);
	ga_w32(&b, 3u);
	ga_w32(&b, GA_M_EP);  ga_w32(&b, 1u); ga_w32(&b, 0x08001015u); ga_w32(&b, 8u); ga_w32(&b, 0u); ga_w32(&b, 1u);
	ga_w32(&b, GA_M_CNV); ga_w32(&b, 1u); ga_w32(&b, 0x08001015u); ga_w32(&b, 8u); ga_w32(&b, 1u); ga_w32(&b, 1u);
	ga_w32(&b, GA_M_TDM); ga_w32(&b, 1u); ga_w32(&b, 0x08001015u); ga_w32(&b, 8u); ga_w32(&b, 1u); ga_w32(&b, 0u);
	ga_pad8(&b);

	/* 5. Module connections: M_EP:1 -> M_CNV:2, M_CNV:1 -> M_TDM:2 */
	ga_phdr(&b, 1u, GA_MOD_PARAM_CONN, 36u);
	ga_w32(&b, 2u);
	ga_w32(&b, GA_M_EP); ga_w32(&b, 1u); ga_w32(&b, GA_M_CNV); ga_w32(&b, 2u);
	ga_w32(&b, GA_M_CNV); ga_w32(&b, 1u); ga_w32(&b, GA_M_TDM); ga_w32(&b, 2u);
	ga_pad8(&b);

	tell("adsp: gpr: GRAPH_OPEN payload=%u bytes\n", b.pos);
	if (!ga_apm_cmd("GRAPH_OPEN", GA_GPR_PORT_APM, GA_APM_CMD_GRAPH_OPEN, b.p, b.pos, NULL)) {
		return false;
	}
	ga.graph_open = true;
	return true;
}

static bool
ga_param_cfg(const char *label, uint32_t iid, uint32_t pid, const void *data, uint32_t len)
{
	uint8_t pl[64];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	ga_phdr(&b, iid, pid, len);
	if (len != 0u) {
		memcpy(b.p + b.pos, data, len);
		b.pos += len;
	}
	return ga_apm_cmd(label, GA_GPR_PORT_APM, GA_APM_CMD_SET_CFG, b.p, b.pos, NULL);
}

static bool
ga_graph_cfg(void)
{
	uint8_t pl[192];
	struct ga_buf b;

	/* 1. WR_SH_MEM_EP media format: PCM 32-bit LE stereo @ ga.rate */
	b = (struct ga_buf){ pl, 0, sizeof(pl) };
	ga_phdr(&b, GA_M_EP, GA_PARAM_MEDIA_FORMAT, 30u);
	ga_w32(&b, 1u); /* FIXED_POINT */
	ga_w32(&b, GA_MEDIA_FMT_PCM);
	ga_w32(&b, 18u); /* sizeof(payload) for 2 channels */
	ga_w32(&b, ga.rate);
	ga_w16(&b, 32u); /* bit_width */
	ga_w16(&b, 1u);  /* LSB aligned */
	ga_w16(&b, 32u); /* bits_per_sample */
	ga_w16(&b, 31u); /* q_factor */
	ga_w16(&b, 1u);  /* little endian */
	ga_w16(&b, 2u);  /* 2 channels */
	ga_w8(&b, 1u); ga_w8(&b, 2u); /* FL, FR */
	ga_pad8(&b);
	if (!ga_apm_cmd("EP_MF_32B", GA_M_EP, GA_APM_CMD_SET_CFG, b.p, b.pos, NULL)) {
		return false;
	}

	/* 2. PCM_CNV output: 32-bit LE stereo, de-interleaved unpacked (TDM sink input) */
	b = (struct ga_buf){ pl, 0, sizeof(pl) };
	ga_phdr(&b, GA_M_CNV, GA_PARAM_PCM_OUTPUT_FMT, 30u);
	ga_w32(&b, 1u); /* FIXED_POINT */
	ga_w32(&b, GA_MEDIA_FMT_PCM);
	ga_w32(&b, 18u); /* sizeof(payload) for 2 channels */
	ga_w16(&b, 32u); /* bit_width */
	ga_w16(&b, 1u);  /* LSB aligned */
	ga_w16(&b, 32u); /* bits_per_sample */
	ga_w16(&b, 31u); /* q_factor */
	ga_w16(&b, 1u);  /* little endian */
	ga_w16(&b, 3u);  /* DEINTERLEAVED_UNPACKED */
	ga_w16(&b, 0u);  /* reserved */
	ga_w16(&b, 2u);  /* 2 channels */
	ga_w8(&b, 1u); ga_w8(&b, 2u); /* FL, FR */
	ga_pad8(&b);
	if (!ga_apm_cmd("CNV_OUT_32B", GA_M_CNV, GA_APM_CMD_SET_CFG, b.p, b.pos, NULL)) {
		return false;
	}

	/* 3. TDM_SINK parameters, one SET_CFG each */
	{
		uint8_t data[32];
		struct ga_buf db;
		uint32_t fsf = 1u;

		db = (struct ga_buf){ data, 0, sizeof(data) };
		ga_w32(&db, ga.rate);
		ga_w16(&db, 32u);
		ga_w16(&db, 2u);
		ga_w32(&db, 1u);
		if (!ga_param_cfg("TDM_MF", GA_M_TDM, GA_PARAM_HW_EP_MF_CFG, data, db.pos)) {
			return false;
		}
		if (!ga_param_cfg("TDM_FSF", GA_M_TDM, GA_PARAM_HW_EP_FRAME_SZ_FACTOR, &fsf, 4u)) {
			return false;
		}

		db = (struct ga_buf){ data, 0, sizeof(data) };
		ga_w32(&db, ga.lpaif_type);
		ga_w32(&db, ga.intf_idx);
		ga_w16(&db, 1u);
		ga_w16(&db, 1u);
		ga_w32(&db, ga.slot_mask);
		ga_w16(&db, (uint16_t)ga.nslots);
		ga_w16(&db, 32u);
		ga_w16(&db, (uint16_t)ga.sync_mode);
		ga_w16(&db, 0u);
		ga_w16(&db, 1u);
		ga_w16(&db, 0u);
		if (!ga_param_cfg("TDM_INTF", GA_M_TDM, GA_PARAM_TDM_INTF_CFG, data, db.pos)) {
			return false;
		}

		db = (struct ga_buf){ data, 0, sizeof(data) };
		ga_w16(&db, (uint16_t)ga.lane_mask);
		ga_w16(&db, 0u);
		if (!ga_param_cfg("TDM_LANE", GA_M_TDM, GA_PARAM_TDM_LANE_CFG, data, db.pos)) {
			return false;
		}
	}
	return true;
}

static void
ga_send_buf(uint32_t offset, uint32_t bytes, uint32_t token)
{
	uint8_t pl[44];
	struct ga_buf b = { pl, 0, sizeof(pl) };

	ga_w32(&b, (uint32_t)(GA_IOVA_BASE + offset));
	ga_w32(&b, (uint32_t)ga.iova_msw);
	ga_w32(&b, ga.mem_map_handle);
	ga_w32(&b, bytes);
	ga_w32(&b, 0u); /* ts_lsw */
	ga_w32(&b, 0u); /* ts_msw */
	ga_w32(&b, 0u); /* flags */
	ga_w32(&b, 0u); /* md_addr_lsw */
	ga_w32(&b, 0u); /* md_addr_msw */
	ga_w32(&b, 0u); /* md_map_handle */
	ga_w32(&b, 0u); /* md_buf_size */
	(void)gpr_send_raw(GA_M_EP, token, GA_CMD_WR_DATA_BUF_V2, b.p, b.pos);
}

/* ---- /dev/darwin-audio live sink --------------------------------------------------------------- */

static uint32_t
ga_audio_sink(const int16_t *frames, uint32_t count)
{
	uint32_t taken = 0;

	if (!ga.active) {
		return 0;
	}
	ga.sink_writes++;
	while (taken < count) {
		uint32_t h = ga.r_head;
		uint32_t next = (h + 1u) % GA_RING_FRAMES;
		if (next == ga.r_tail) {
			ga.sink_dropped += count - taken;
			break;
		}
		ga.ring[h * 2] = frames[taken * 2];
		ga.ring[h * 2 + 1] = frames[taken * 2 + 1];
		OSMemoryBarrier();
		ga.r_head = next;
		taken++;
	}
	return taken;
}

static void
ga_teardown(void)
{
	if (ga.amps_running) {
		darwin_speaker_stop();
		ga.amps_running = false;
	}
	if (ga.graph_started) {
		(void)ga_sg_list("STOP", GA_APM_CMD_GRAPH_STOP);
		ga.graph_started = false;
	}
	if (ga.graph_open) {
		(void)ga_sg_list("CLOSE", GA_APM_CMD_GRAPH_CLOSE);
		ga.graph_open = false;
	}
	if (ga.mem_mapped) {
		uint8_t pl[4];
		memcpy(pl, &ga.mem_map_handle, 4);
		(void)gpr_send_wait(GA_GPR_PORT_APM, ++ga.token_seq, GA_APM_CMD_SHARED_MEM_UNMAP, pl, 4, 1000);
		ga.mem_mapped = false;
	}
	if (ga.clk_id_active) {
		ga_prm_clk_rel(ga.clk_id_active);
		ga.clk_id_active = 0;
	}
	if (ga.va_clk_active) {
		ga_prm_clk_rel(0x307u);
		ga.va_clk_active = false;
	}
	(void)ga_prm_core(false);
	ga_smmu_down();
}

/* Integer 440 Hz sine LUT (one full cycle = 218 samples @ 96 kHz, peak ~-24 dBFS in Q31) */
static int32_t
ga_chime_sample(uint32_t idx, uint32_t rate)
{
	static const int16_t sin64[64] = {
		    0,  3212,  6393,  9512, 12539, 15446, 18204, 20787,
		23170, 25329, 27245, 28898, 30273, 31356, 32137, 32609,
		32767, 32609, 32137, 31356, 30273, 28898, 27245, 25329,
		23170, 20787, 18204, 15446, 12539,  9512,  6393,  3212,
		    0, -3212, -6393, -9512,-12539,-15446,-18204,-20787,
		-23170,-25329,-27245,-28898,-30273,-31356,-32137,-32609,
		-32767,-32609,-32137,-31356,-30273,-28898,-27245,-25329,
		-23170,-20787,-18204,-15446,-12539, -9512, -6393, -3212,
	};
	uint32_t phase = (uint32_t)(((uint64_t)idx * 440ull * 64ull / rate) & 63ull);
	/* -24 dBFS ≈ 0.0625 = >> 4 */
	return ((int32_t)sin64[phase] << 12);
}

static void
ga_run(uint32_t mode)
{
	uint32_t clk_override = 0, lpi_write = 0, keep = 0, revote = 0, va_clk = 0;
	uint32_t clk_attr = 1u; /* PRM clock_attri: 1 = INTERNAL (attr=4 suspected of ADSP reset!) */
	uint32_t bclk;
	const uint8_t *acf = NULL;
	uint64_t acf_size = 0;

	ga.rate = 96000u;
	ga.nslots = 4u;
	ga.slot_mask = 0x3u;
	ga.lane_mask = 2u;  /* Forte ACDB: lane 1 (SD1) */
	ga.lpaif_type = 3u; /* LPAIF_VA */
	ga.intf_idx = 0u;   /* this DSP rejects Forte ACDB index 2 */
	ga.sync_mode = 0u;  /* SHORT */
	ga.below = 144u;    /* -18 dB under Android's level */
	PE_parse_boot_argn("gpr_rate", &ga.rate, sizeof(ga.rate));
	PE_parse_boot_argn("gpr_slots", &ga.nslots, sizeof(ga.nslots));
	PE_parse_boot_argn("gpr_slot_mask", &ga.slot_mask, sizeof(ga.slot_mask));
	PE_parse_boot_argn("gpr_lane", &ga.lane_mask, sizeof(ga.lane_mask));
	PE_parse_boot_argn("gpr_lpaif", &ga.lpaif_type, sizeof(ga.lpaif_type));
	PE_parse_boot_argn("gpr_intf", &ga.intf_idx, sizeof(ga.intf_idx));
	PE_parse_boot_argn("gpr_sync", &ga.sync_mode, sizeof(ga.sync_mode));
	PE_parse_boot_argn("gpr_below", &ga.below, sizeof(ga.below));
	PE_parse_boot_argn("gpr_clk", &clk_override, sizeof(clk_override));
	PE_parse_boot_argn("gpr_attr", &clk_attr, sizeof(clk_attr));
	PE_parse_boot_argn("gpr_revote", &revote, sizeof(revote));
	PE_parse_boot_argn("gpr_lpi", &lpi_write, sizeof(lpi_write));
	PE_parse_boot_argn("gpr_va_clk", &va_clk, sizeof(va_clk));
	PE_parse_boot_argn("gpr_keep", &keep, sizeof(keep));

	bclk = ga.rate * ga.nslots * 32u;
	tell("adsp: gpr: audio start mode=%u rate=%u slots=%u mask=%#x lane=%#x lpaif=%u idx=%u sync=%u bclk=%u\n",
	    mode, ga.rate, ga.nslots, ga.slot_mask, ga.lane_mask, ga.lpaif_type, ga.intf_idx, ga.sync_mode, bclk);

	/* Summarize DSP intents (one line) */
	{
		unsigned icnt = 0;
		uint32_t max_sz = 0;
		for (unsigned i = 0; i < sizeof(glink.channel[CHANNEL_ADSP_APPS].their_intents) /
		    sizeof(glink.channel[CHANNEL_ADSP_APPS].their_intents[0]); i++) {
			if (glink.channel[CHANNEL_ADSP_APPS].their_intents[i].there) {
				icnt++;
				if (glink.channel[CHANNEL_ADSP_APPS].their_intents[i].size > max_sz) {
					max_sz = glink.channel[CHANNEL_ADSP_APPS].their_intents[i].size;
				}
			}
		}
		tell("adsp: gpr: their intents: %u, max size=%#x\n", icnt, max_sz);
	}

	/* Pause briefly so ADB is definitely attached if anything resets */
	sleep_ms(3000);
	tell("adsp: gpr: -> PRM_LPASS_ON\n");
	if (!ga_prm_core(true)) {
		tell("adsp: gpr: PRM LPASS_CORE vote failed\n");
		return;
	}
	tell("adsp: gpr: -> read lpi gpio6..9 (ro=%u)\n", lpi_write == 0 ? 1u : 0u);
	ga_inspect_pins(lpi_write != 0);
	sleep_ms(200);

	/* Optional VA_CORE_MCLK (0x307 = 775, 19.2 MHz) enabled for LPAIF_VA */
	if (va_clk) {
		uint32_t st = 0;
		tell("adsp: gpr: voting VA_CORE_MCLK 0x307\n");
		if (ga_prm_clk_req(0x307u, 19200000u, 1u, &st)) {
			ga.va_clk_active = true;
		}
		sleep_ms(200);
	}
	/* Primary TDM clock from chenfeng Android dmesg: get_tdm_clk_id = 520 (0x208) */
	{
		uint32_t target_clk = clk_override ? clk_override : 0x208u;
		uint32_t st = 0;
		tell("adsp: gpr: voting TDM clk %#x freq=%u attr=%u\n", target_clk, bclk, clk_attr);
		if (ga_prm_clk_req(target_clk, bclk, clk_attr, &st)) {
			ga.clk_id_active = target_clk;
		}
	}
	sleep_ms(500);
	tell("adsp: gpr: chosen PRM clk_id=%#x attr=%u\n", ga.clk_id_active, clk_attr);

	if (!ga_smmu_up() || !ga_mem_map() || !ga_graph_open() || !ga_graph_cfg()) {
		if (!keep) {
			ga_teardown();
		}
		return;
	}
	if (!ga_sg_list("PREPARE", GA_APM_CMD_GRAPH_PREPARE) || !ga_sg_list("START", GA_APM_CMD_GRAPH_START)) {
		if (!keep) {
			ga_teardown();
		}
		return;
	}
	/* Optional re-vote (gpr_revote=1) */
	if (revote && ga.clk_id_active) {
		uint32_t st = 0;
		(void)ga_sg_list("STOP_RV", GA_APM_CMD_GRAPH_STOP);
		ga_prm_clk_rel(ga.clk_id_active);
		(void)ga_prm_clk_req(ga.clk_id_active, bclk, clk_attr, &st);
		(void)ga_sg_list("PREP_RV", GA_APM_CMD_GRAPH_PREPARE);
		(void)ga_sg_list("START_RV", GA_APM_CMD_GRAPH_START);
	}
	ga.graph_started = true;
	sleep_ms(100);

	/* Only inspect LPI gpio6..9 (and mux if gpr_lpi=1); NEVER touch tlmm egpio_en blindly! */
	ga_inspect_pins(lpi_write != 0);
	ga_check_tdm_edges(lpi_write ? "after START+lpi6..9" : "after START (ro)");

	/* Also check AW88261 state after resets high */
	darwin_speaker_reset_high();
	(void)darwin_speaker_check_pll();
	ga_smmu_faults();

	if (mode == 1) {
		if (!keep) {
			ga_teardown();
		}
		return;
	}

	acf = darwin_adsp_fw_file("aw882xx_acf.bin", &acf_size);
	if (acf == NULL || acf_size == 0) {
		tell("adsp: gpr: no fw/aw882xx_acf.bin\n");
		if (!keep) {
			ga_teardown();
		}
		return;
	}
	tell("adsp: gpr: loaded aw882xx_acf.bin (%llu bytes)\n", acf_size);
	if (!darwin_speaker_prepare(acf, acf_size)) {
		darwin_adsp_fw_free(acf, acf_size);
		if (!keep) {
			ga_teardown();
		}
		return;
	}
	darwin_adsp_fw_free(acf, acf_size);

	if (mode == 2) {
		const uint32_t period_frames = ga.rate * GA_PERIOD_MS / 1000u; /* 960 @ 96k */
		const uint32_t period_bytes = period_frames * 2u * 4u;        /* 7680 B */
		const uint32_t slots = 4u;
		const uint32_t total_bufs = 200u;                             /* 2 seconds */
		uint32_t sent = 0, done_before = os_atomic_load(&gpr_state.done_count, acquire);
		uint32_t done_cnt = 0, inflight = 0, idle = 0, sample_idx = 0;

		if (!darwin_speaker_start()) {
			tell("adsp: gpr: darwin_speaker_start failed\n");
			if (!keep) {
				ga_teardown();
			}
			return;
		}
		ga.amps_running = true;
		(void)darwin_speaker_volume(ga.below, 20);
		tell("adsp: gpr: PLAYING 2s 440Hz chime (%u B/buf, -%u.%03u dB)\n",
		    period_bytes, ga.below / 8, (ga.below % 8) * 125);

		while (done_cnt < total_bufs && idle < 100 && gpr_state.wanted) {
			while (inflight < 3u && sent < total_bufs) {
				uint32_t off = (sent % slots) * 8192u;
				int32_t *dst = (int32_t *)(ga.dma_buf + off);
				for (uint32_t i = 0; i < period_frames; i++) {
					int32_t s = ga_chime_sample(sample_idx++, ga.rate);
					dst[i * 2] = s;
					dst[i * 2 + 1] = s;
				}
				darwin_cache_flush(ga.dma_buf + off, ga.dma_buf + off + period_bytes);
				ga_send_buf(off, period_bytes, 0xBB00u + sent);
				sent++;
				inflight++;
			}
			sleep_ms(5);
			uint32_t now_done = os_atomic_load(&gpr_state.done_count, acquire) - done_before;
			if (now_done > done_cnt) {
				inflight -= (now_done - done_cnt);
				done_cnt = now_done;
				idle = 0;
			} else {
				idle++;
			}
		}
		tell("adsp: gpr: chime done: sent=%u done_v2=%u last_status=%#x\n",
		    sent, done_cnt, gpr_state.done_status);
		ga_smmu_faults();
		(void)darwin_speaker_monitor(true);
		(void)darwin_speaker_healthy();
		if (!keep) {
			ga_teardown();
		}
		return;
	}

	/* mode == 3: live /dev/darwin-audio sink */
	if (mode == 3) {
		const uint32_t period_frames = ga.rate * GA_PERIOD_MS / 1000u;
		const uint32_t in_frames = (ga.rate == 96000u) ? period_frames / 2u : period_frames;
		const uint32_t period_bytes = period_frames * 2u * 4u;
		const uint32_t slots = 4u;
		const uint32_t prebuf_frames = in_frames * 4u; /* 40 ms prebuffer */
		uint32_t slot = 0, inflight = 0, done_before = os_atomic_load(&gpr_state.done_count, acquire);
		uint32_t done_cnt = 0, quiet_ms = 0, mon_ms = 0, wait_ms = 0, underruns = 0;
		bool prebuffered = false;
		int16_t prev_l = 0, prev_r = 0;

		ga.active = true;
		darwin_audio_set_sink("the speakers (AudioReach/SPF GPR)", ga_audio_sink);
		tell("adsp: gpr: live audio sink active (max level -%u.%03u dB)\n",
		    ga.below / 8, (ga.below % 8) * 125);

		while (gpr_state.wanted) {
			uint32_t now_done = os_atomic_load(&gpr_state.done_count, acquire) - done_before;
			if (now_done > done_cnt) {
				inflight -= (now_done - done_cnt);
				done_cnt = now_done;
			}
			uint32_t head = ga.r_head;
			OSMemoryBarrier();
			uint32_t tail = ga.r_tail;
			uint32_t avail = (head + GA_RING_FRAMES - tail) % GA_RING_FRAMES;
			if (avail > 0 && !ga.amps_running) {
				if (darwin_speaker_start()) {
					ga.amps_running = true;
					ga.last_vol_gen = 0;
					(void)darwin_speaker_volume(ga.below, 5);
					quiet_ms = 0;
					wait_ms = 0;
					underruns = 0;
					prebuffered = false;
				}
			}
			if (ga.amps_running) {
				uint32_t vb = 0, vg = 0;
				bool vm = false;
				if (darwin_audio_volume(&vb, &vm, &vg) && vg != ga.last_vol_gen) {
					ga.last_vol_gen = vg;
					ga.cur_below = vb;
					ga.cur_muted = vm;
					(void)darwin_speaker_volume(vm ? 720u : ga.below + vb, 1);
				}
				if (avail > 0) {
					quiet_ms = 0;
				}
				if (!prebuffered) {
					if (avail >= prebuf_frames || wait_ms >= 60u) {
						prebuffered = true;
					} else if (avail > 0) {
						wait_ms += 2u;
					}
				}
				while (prebuffered && inflight < slots &&
				    (avail >= in_frames || (avail > 0 && inflight <= 1u) || (avail == 0 && inflight <= 1u && quiet_ms < 200u))) {
					uint32_t off = (slot % slots) * 8192u;
					int32_t *dst = (int32_t *)(ga.dma_buf + off);
					uint32_t took = 0;
					for (uint32_t i = 0; i < in_frames; i++) {
						int16_t l = 0, r = 0;
						if (tail != head) {
							l = ga.ring[tail * 2];
							r = ga.ring[tail * 2 + 1];
							tail = (tail + 1u) % GA_RING_FRAMES;
							took++;
						}
						if (ga.rate == 96000u) {
							int32_t ml = ((int32_t)prev_l + (int32_t)l) >> 1;
							int32_t mr = ((int32_t)prev_r + (int32_t)r) >> 1;
							dst[i * 4]     = (int32_t)((uint32_t)ml << 16);
							dst[i * 4 + 1] = (int32_t)((uint32_t)mr << 16);
							dst[i * 4 + 2] = (int32_t)((uint32_t)l << 16);
							dst[i * 4 + 3] = (int32_t)((uint32_t)r << 16);
						} else {
							dst[i * 2]     = (int32_t)((uint32_t)l << 16);
							dst[i * 2 + 1] = (int32_t)((uint32_t)r << 16);
						}
						prev_l = l;
						prev_r = r;
					}
					OSMemoryBarrier();
					ga.r_tail = tail;
					if (took > 0 && took < in_frames) {
						underruns++;
					}
					avail = (head + GA_RING_FRAMES - tail) % GA_RING_FRAMES;
					darwin_cache_flush(ga.dma_buf + off, ga.dma_buf + off + period_bytes);
					ga_send_buf(off, period_bytes, 0xCC00u + slot);
					slot++;
					inflight++;
				}
				mon_ms += 2u;
				if (mon_ms >= 5000u) {
					mon_ms = 0;
					(void)darwin_speaker_monitor(false);
					if (!darwin_speaker_healthy()) {
						ga.amps_running = false;
					}
				}
				if (avail == 0) {
					quiet_ms += 2u;
					if (quiet_ms >= 2000u && inflight == 0) {
						tell("adsp: gpr: amps stopped (underruns=%u dropped=%u writes=%llu)\n",
						    underruns, ga.sink_dropped, ga.sink_writes);
						darwin_speaker_stop();
						ga.amps_running = false;
						quiet_ms = 0;
						prebuffered = false;
						wait_ms = 0;
					}
				}
			}
			sleep_ms(2);
		}
		ga.active = false;
		darwin_audio_set_sink("nothing", NULL);
		ga_teardown();
	}
}

#endif /* _DARWIN_GPR_AUDIO_H_ */
