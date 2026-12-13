// SPDX-License-Identifier: (GPL-2.0 OR MIT)
/*
 * AppSandbox virtual DRM driver — CRTC + encoder + vblank pacing.
 *
 * No real scanout: the CRTC's atomic_enable/disable and atomic_flush are
 * essentially no-ops, with the single exception that we arm a page-flip
 * event in atomic_flush so userspace sees swap completion.
 */

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_encoder.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>

#include "asb_drm.h"

/* --------------------------------------------------------------------------
 * CRTC atomic callbacks
 * -------------------------------------------------------------------------- */

static void asb_crtc_atomic_enable(struct drm_crtc *crtc,
                                   struct drm_atomic_state *state)
{
	drm_crtc_vblank_on(crtc);
}

static void asb_crtc_atomic_disable(struct drm_crtc *crtc,
                                    struct drm_atomic_state *state)
{
	struct asb_device *asb = crtc_to_asb(crtc);

	drm_crtc_vblank_off(crtc);
	asb_gpu_update(asb, NULL, NULL);
}

static void asb_crtc_atomic_flush(struct drm_crtc *crtc,
                                  struct drm_atomic_state *state)
{
	struct drm_pending_vblank_event *event = crtc->state->event;
	unsigned long flags;

	if (!event)
		return;

	crtc->state->event = NULL;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

static const struct drm_crtc_helper_funcs asb_crtc_helper_funcs = {
	.atomic_enable  = asb_crtc_atomic_enable,
	.atomic_disable = asb_crtc_atomic_disable,
	.atomic_flush   = asb_crtc_atomic_flush,
};

static const struct drm_crtc_funcs asb_crtc_funcs = {
	.set_config             = drm_atomic_helper_set_config,
	.page_flip              = drm_atomic_helper_page_flip,
	.reset                  = drm_atomic_helper_crtc_reset,
	.destroy                = drm_crtc_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_crtc_destroy_state,

	DRM_CRTC_VBLANK_TIMER_FUNCS,
};

/* --------------------------------------------------------------------------
 * Init / fini
 * -------------------------------------------------------------------------- */

int asb_mode_init(struct asb_device *asb)
{
	struct drm_device *drm = &asb->drm;
	int ret;

	ret = drm_crtc_init_with_planes(drm, &asb->crtc,
	                                &asb->primary_plane,
	                                &asb->cursor_plane,
	                                &asb_crtc_funcs, "asb-crtc");
	if (ret)
		return ret;
	drm_crtc_helper_add(&asb->crtc, &asb_crtc_helper_funcs);

	ret = drm_simple_encoder_init(drm, &asb->encoder,
	                              DRM_MODE_ENCODER_VIRTUAL);
	if (ret)
		return ret;
	asb->encoder.possible_crtcs = 1 << 0;       /* our single CRTC */

	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;

	return 0;
}

void asb_mode_fini(struct asb_device *asb)
{
	asb_gpu_fini(asb);
}
