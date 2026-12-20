/*
 * What the drivers of one Qualcomm SoC share while each starts its own part beside the others: the
 * mailbox to the always-on processor (one message at a time), the allocation of items in the shared
 * memory (whose hardware lock both the Wi-Fi and the audio DSP take under the same number, so it does not
 * keep the two apart), RPMh's sequencer (TCS 0 of the RSC), a free match register and context of the
 * SMMU, found and taken, and TrustZone's SCM (one call at a time: two PAS headers handed over
 * at once, Wi-Fi and audio, are both refused). darwin_wifi.c, darwin_adsp.c, darwin_sound.c and darwin_camera.c use them.
 */
#include <kern/locks.h>

static LCK_GRP_DECLARE(darwin_soc_lock_group, "darwin-soc");

LCK_MTX_DECLARE(darwin_aop_mailbox_lock, &darwin_soc_lock_group);
LCK_MTX_DECLARE(darwin_smem_alloc_lock, &darwin_soc_lock_group);
LCK_MTX_DECLARE(darwin_rsc_lock, &darwin_soc_lock_group);
LCK_MTX_DECLARE(darwin_smmu_lock, &darwin_soc_lock_group);
LCK_MTX_DECLARE(darwin_scm_lock, &darwin_soc_lock_group);       /* TrustZone: one SCM call at a time, as Linux's qcom_scm */
