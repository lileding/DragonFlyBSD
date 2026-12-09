#include <drm/display/drm_dp_mst_helper.h>
static int
test_dp(void)
{
	static struct drm_dp_mst_topology_mgr mgr;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_dp_mst_topology_state *top;
	u8 status[DP_LINK_STATUS_SIZE];

	/* Link payload in kB/s, not the dividend rounded to a multiple. */
	CK(DIV_ROUND_DOWN_ULL(17, 5) == 3);
	CK(drm_dp_max_dprx_data_rate(162000, 1) == 162000);
	CK(drm_dp_max_dprx_data_rate(162000, 2) == 324000);
	CK(drm_dp_max_dprx_data_rate(270000, 4) == 1080000);
	CK(drm_dp_max_dprx_data_rate(1000000, 4) == 4835500);
	kprintf("DPBW PASS RBR, HBR and UHBR payload rates\n");

	dpcd[DP_LANE0_1_STATUS] = 0x11;
	dpcd[DP_ADJUST_REQUEST_LANE0_1] = 0x60;
	OK(drm_dp_dpcd_read_link_status(&aux, status));
	CK(drm_dp_clock_recovery_ok(status, 2) && !drm_dp_clock_recovery_ok(status, 4));
	CK(!drm_dp_channel_eq_ok(status, 2));
	CK(drm_dp_get_adjust_request_voltage(status, 1) ==
	    DP_TRAIN_VOLTAGE_SWING_LEVEL_2);
	CK(drm_dp_get_adjust_request_pre_emphasis(status, 1) ==
	    DP_TRAIN_PRE_EMPH_LEVEL_1);
	dpcd[DP_LANE0_1_STATUS] = dpcd[DP_LANE2_3_STATUS] = 0x77;
	dpcd[DP_LANE_ALIGN_STATUS_UPDATED] = DP_INTERLANE_ALIGN_DONE;
	OK(drm_dp_dpcd_read_link_status(&aux, status));
	CK(drm_dp_clock_recovery_ok(status, 4) && drm_dp_channel_eq_ok(status, 4));
	kprintf("LINK PASS DPCD clock recovery, voltage, pre-emphasis and channel "
	        "equalization\n");
	OK(drm_dp_mst_topology_mgr_init(&mgr, d, &aux, 16, 4, con.base.id));
	drm_modeset_acquire_init(&ctx, 0);
	state = drm_atomic_state_alloc(d);
	CK(state);
	state->acquire_ctx = &ctx;
	top = drm_atomic_get_mst_topology_state(state, &mgr);
	CK(!IS_ERR_OR_NULL(top) && top->mgr == &mgr);
	CK(top->total_avail_slots == 63 && top->start_slot == 1);
	drm_dp_mst_update_slots(top, DP_CAP_ANSI_128B132B);
	CK(top->total_avail_slots == 64 && top->start_slot == 0);
	drm_dp_mst_update_slots(top, DP_CAP_ANSI_8B10B);
	CK(top->total_avail_slots == 63 && top->start_slot == 1);
	CK(drm_dp_calc_pbn_mode(148500, 24 << 4) == 532);
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	drm_dp_mst_topology_mgr_destroy(&mgr);
	kprintf("MST PASS manager, atomic state, 8b/10b and 128b/132b slots, PBN\n");
	return 0;
}
