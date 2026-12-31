/*
 * gcm_ss.inc -- the GCM_ save-state section's field list: every static of
 * cellGcmSys.c (and the two RSX registers rsx_commands.c keeps) that the guest
 * can observe or that decides what the FIFO walker does next. One FIELDS
 * record, "gcm"; runtime/savestate/ss_state.h, engine design 6.2.
 *
 * Included once, at the END of cellGcmSys.c (it names that file's statics):
 *     SS_F(v)   a static           -> SS_FIELD(v)
 *     SS_FV(v)  a volatile static  -> the same field, its address cast through
 *                                     uintptr_t (a plain (void*) drops the
 *                                     qualifier, with a warning)
 *     SS_FVH(v) the same, SS_FF_HOST: host state a load deliberately changes
 *                                     (M4c's fidelity check skips it; flags
 *                                     are not part of the layout hash)
 * Names are the variables' own: renaming one makes old images refuse with its
 * name, which is the point. A struct that changes size refuses the same way
 * (s_rsx_state most of all: rsx_state is one field, 26 KB, no pointers -- a
 * member added to it is saved with no change here).
 *
 * Deliberately NOT here (config/ss_manifest.txt has every one):
 *   s_ref_q / s_ref_qhead / s_ref_qtail  the BLOB "ref_queue" instead: the
 *       queued fences oldest first, the ring normalised to head 0
 *   s_imm_verts (rsx_commands.c)          the BLOB "imm_verts": the vertices an
 *       immediate-mode primitive has emitted so far (s_rsx_state.imm_count)
 *   s_acq_t0 / s_park_t0                  TIME anchors gcm.acq_age_ms /
 *       gcm.park_age_ms (ps3_ms_now instants; their age is what a load needs)
 *   s_gcm_pumping                         0, asserted by the section's check()
 *   s_wake, s_pass_early                  the idle wait's watch: re-derived by
 *       the next pass (a load resets them to "none")
 *   s_ref_poll_pub / s_ref_walk_pub       publication pacing (QPC instants)
 *   s_gcm_fifo_lock, s_ref_pub_lock, s_gcm_kick_ev, s_qpc_*, s_ref_freq
 *                                         host locks, a HANDLE, QPC constants
 *   s_flip_handler .. s_queue_handler     legacy host-typed slots nothing
 *       reads; the guest forms (*_opd / *_code) are here
 *   g_ftr_*, s_tr_*, s_wdbg, s_wk_*, pacing (gcm_flip_pace, gcm_vsync_pace),
 *   the function-local log limits         diagnostics, configuration, host
 *       frame pacing
 * Labels, the control register (put / get / ref) and the offset tables the
 * guest indexes live in guest memory (VM_HLE_INJECT_BASE): GMEM has them.
 */

/* context and init */
SS_F(s_gcm_initialized)
SS_F(s_gcm_context_ea)
SS_F(s_gcm_ctx_out_ea)
SS_F(s_gcm_syscall_mode)
SS_F(s_config)
SS_F(s_control)
SS_F(s_default_fifo_mode)
SS_F(s_default_fifo_size)
SS_F(s_debug_level)

/* local memory and the IO maps */
SS_F(s_local_offset_page)
SS_F(s_io_address_table)
SS_F(s_ea_address_table)
SS_F(s_local_mem_allocated)
SS_F(s_io_mappings)
SS_F(s_io_mapping_count)
SS_F(s_io_map_reserved)
SS_F(s_io_alloc_next)

/* display buffers and flips (s_last_flip_time: get_timestamp_ns, see M4c) */
SS_F(s_flip_mode)
SS_F(s_flip_status)
SS_FV(s_flip_request_count)
SS_FVH(s_flip_pending)        /* the frame clock's "present first": a load drops it */
SS_F(s_display_buffers)
SS_F(s_display_buffer_set)
SS_F(s_current_display_buffer_id)
SS_F(s_last_flip_time)
SS_F(s_vblank_count)
SS_F(s_vblank_frequency)
SS_F(s_second_v_frequency)

/* interrupts not yet delivered (ppu_gcm_pump) */
SS_FV(s_gcm_pending)
SS_FV(s_user_command)
SS_FV(s_user_pending)

/* the guest's handlers: OPD and code EAs */
SS_F(g_gcm_handler_mask)
SS_F(g_gcm_driver_info_ea)
SS_F(s_flip_handler_opd)
SS_F(s_vblank_handler_opd)
SS_F(s_user_handler_opd)
SS_F(s_second_v_handler_opd)
SS_F(s_flip_handler_code)
SS_F(s_vblank_handler_code)

/* tiles, zcull, reports (1 MB), labels (a host copy), notify */
SS_F(s_tiles)
SS_F(s_zcull)
SS_F(s_report_data)
SS_F(s_labels)
SS_F(s_notify_data)

/* the FIFO walker: where it is, what it waits at, what its watchdogs remember */
SS_F(s_fifo_getoff)
SS_F(s_fifo_calloff)
SS_F(s_last_ring_off)
SS_FV(g_gcm_fifo_drained_ea)
SS_F(s_sema_offset)
SS_F(s_acq_pos)
SS_F(s_park_off)
SS_F(s_catchup_run)
SS_F(s_circle_burned)
SS_F(s_stuck_last)
SS_F(s_stuck_n)
SS_F(s_title_overran)
SS_F(s_spu_blk)
SS_F(s_spu_blk_w)

/* the 2D engines' method state (NV3062 / NV308A, NV3089, NV309E) */
SS_F(s_gcm2d)
SS_F(s_nv3089)
SS_F(s_nv309e)

/* the command processor: its register file, and rsx_commands.c's two registers */
SS_F(s_rsx_state)
SS_F(s_rsx_inited)
SS_F(g_rsx_last_reference)
SS_F(g_rsx_sem_off)

/* the VRAM upload registry (guest EAs and sizes) */
SS_F(s_uploads)
SS_F(s_upload_n)
