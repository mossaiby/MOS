# MOS test report

Generated 2026-12-24 21:13:52

| Test | Subsystem | Result | Details |
|---|---|---|---|
| format_mixed | common | PASS |  |
| format_truncate | common | PASS |  |
| sha256_abc | crypt | PASS |  |
| sha256_empty | crypt | PASS |  |
| sha256_million_a | crypt | PASS |  |
| hmac_sha256_rfc4231 | crypt | PASS |  |
| pbkdf2_sha256_vectors | crypt | PASS |  |
| matches_python_hashlib | crypt | PASS |  |
| new_hash_roundtrip | crypt | PASS |  |
| load | ttf | PASS |  |
| metrics | ttf | PASS |  |
| advance_width | ttf | PASS |  |
| glyph_H_shape | ttf | PASS |  |
| antialiased_edges | ttf | PASS |  |
| glyph_O_curves | ttf | PASS |  |
| utf8_composite_glyph | ttf | PASS |  |
| format | mosfs | PASS |  |
| mount | mosfs | PASS |  |
| fresh_check | mosfs | PASS |  |
| mkdir | mosfs | PASS |  |
| mkdir_exists | mosfs | PASS |  |
| create_no_parent | mosfs | PASS |  |
| create | mosfs | PASS |  |
| write_large | mosfs | PASS |  |
| read_large | mosfs | PASS |  |
| read_offset | mosfs | PASS |  |
| check_after_write | mosfs | PASS |  |
| sparse_write | mosfs | PASS |  |
| sparse_hole_zero | mosfs | PASS |  |
| truncate | mosfs | PASS |  |
| truncate_size | mosfs | PASS |  |
| check_after_truncate | mosfs | PASS |  |
| many_entries | mosfs | PASS |  |
| rename | mosfs | PASS |  |
| rename_replace | mosfs | PASS |  |
| rename_replace_frees | mosfs | PASS |  |
| unlink_open | mosfs | PASS |  |
| orphan_kept | mosfs | PASS |  |
| orphan_not_reused | mosfs | PASS |  |
| orphan_release | mosfs | PASS |  |
| release_linked_noop | mosfs | PASS |  |
| check_after_orphan | mosfs | PASS |  |
| write_past_max | mosfs | PASS |  |
| truncate_past_max | mosfs | PASS |  |
| rmdir_notempty | mosfs | PASS |  |
| rename_into_self | mosfs | PASS |  |
| rmdir | mosfs | PASS |  |
| unlink | mosfs | PASS |  |
| space_reclaimed | mosfs | PASS |  |
| check_final | mosfs | PASS |  |
| remount_persist | mosfs | PASS |  |
| check_detects_corruption | mosfs | PASS |  |
| journal_format | mosfs | PASS |  |
| journal_wraps | mosfs | PASS |  |
| journal_large_write | mosfs | PASS |  |
| journal_replay_restores_commit | mosfs | PASS |  |
| no_journal_volume | mosfs | PASS |  |
| journal_reference | mosfs | PASS |  |
| journal_crash_writethrough | mosfs | PASS |  |
| journal_writeback_reference | mosfs | PASS |  |
| journal_crash_writeback | mosfs | PASS |  |
| rgba.png | image | PASS | max 0 mean 0.000 |
| rgb.png | image | PASS | max 0 mean 0.000 |
| gray.png | image | PASS | max 0 mean 0.000 |
| graya.png | image | PASS | max 0 mean 0.000 |
| pal.png | image | PASS | max 0 mean 0.000 |
| pal4.png | image | PASS | max 0 mean 0.000 |
| bw.png | image | PASS | max 0 mean 0.000 |
| q4_444.jpg | image | PASS | max 3 mean 0.037 |
| q4_420.jpg | image | PASS | max 3 mean 0.032 |
| q4_422.jpg | image | PASS | max 2 mean 0.029 |
| prog_420.jpg | image | PASS | max 2 mean 0.024 |
| prog_444.jpg | image | PASS | max 3 mean 0.037 |
| gray.jpg | image | PASS | max 1 mean 0.018 |
| rst.jpg | image | PASS | max 3 mean 0.032 |
| rgb24.bmp | image | PASS | max 0 mean 0.000 |
| pal8.bmp | image | PASS | max 0 mean 0.000 |
| bw.bmp | image | PASS | max 0 mean 0.000 |
| rgba32.bmp | image | PASS | max 0 mean 0.000 |
| rgb.ppm | image | PASS | max 0 mean 0.000 |
| gray.pgm | image | PASS | max 0 mean 0.000 |
| adam7_rgba.png | image | PASS | max 0 mean 0.000 |
| adam7_gray.png | image | PASS | max 0 mean 0.000 |
| rgb16.png | image | PASS | max 0 mean 0.000 |
| rgba16_adam7.png | image | PASS | max 0 mean 0.000 |
| damaged_files | image | PASS | 1440 decodes |
| scale | image | PASS |  |
| fat12-mount | fsx | PASS |  |
| fat12-readback | fsx | PASS |  |
| fat12-fsck-after-write | fsx | PASS |  |
| fat12-stress | fsx | PASS |  |
| fat12-rename | fsx | PASS |  |
| fat12-truncate | fsx | PASS |  |
| fat12-open-unlink | fsx | PASS |  |
| fat12-delete | fsx | PASS |  |
| fat12-fsck-final | fsx | PASS |  |
| fat12-readonly | fsx | PASS |  |
| fat16-mount | fsx | PASS |  |
| fat16-readback | fsx | PASS |  |
| fat16-fsck-after-write | fsx | PASS |  |
| fat16-stress | fsx | PASS |  |
| fat16-rename | fsx | PASS |  |
| fat16-truncate | fsx | PASS |  |
| fat16-open-unlink | fsx | PASS |  |
| fat16-delete | fsx | PASS |  |
| fat16-fsck-final | fsx | PASS |  |
| fat16-readonly | fsx | PASS |  |
| fat32-mount | fsx | PASS |  |
| fat32-readback | fsx | PASS |  |
| fat32-fsck-after-write | fsx | PASS |  |
| fat32-stress | fsx | PASS |  |
| fat32-rename | fsx | PASS |  |
| fat32-truncate | fsx | PASS |  |
| fat32-open-unlink | fsx | PASS |  |
| fat32-delete | fsx | PASS |  |
| fat32-fsck-final | fsx | PASS |  |
| fat32-readonly | fsx | PASS |  |
| fat32-names-oracle | fsx | PASS |  |
| ext2-1k-mount | fsx | PASS |  |
| ext2-1k-readback | fsx | PASS |  |
| ext2-1k-fsck-after-write | fsx | PASS |  |
| ext2-1k-stress | fsx | PASS |  |
| ext2-1k-rename | fsx | PASS |  |
| ext2-1k-truncate | fsx | PASS |  |
| ext2-1k-open-unlink | fsx | PASS |  |
| ext2-1k-delete | fsx | PASS |  |
| ext2-1k-fsck-final | fsx | PASS |  |
| ext2-1k-readonly | fsx | PASS |  |
| ext2-1k-debugfs-oracle | fsx | PASS |  |
| ext2-1k-sparse | fsx | PASS |  |
| ext2-1k-htree | fsx | PASS |  |
| ext2-1k-symlinks | fsx | PASS |  |
| ext2-1k-cleanup | fsx | PASS |  |
| ext3-mount | fsx | PASS |  |
| ext3-readback | fsx | PASS |  |
| ext3-fsck-after-write | fsx | PASS |  |
| ext3-stress | fsx | PASS |  |
| ext3-rename | fsx | PASS |  |
| ext3-truncate | fsx | PASS |  |
| ext3-open-unlink | fsx | PASS |  |
| ext3-delete | fsx | PASS |  |
| ext3-fsck-final | fsx | PASS |  |
| ext3-readonly | fsx | PASS |  |
| ext3-debugfs-oracle | fsx | PASS |  |
| ext3-sparse | fsx | PASS |  |
| ext3-htree | fsx | PASS |  |
| ext3-symlinks | fsx | PASS |  |
| ext3-cleanup | fsx | PASS |  |
| ext4-mount | fsx | PASS |  |
| ext4-readback | fsx | PASS |  |
| ext4-fsck-after-write | fsx | PASS |  |
| ext4-stress | fsx | PASS |  |
| ext4-rename | fsx | PASS |  |
| ext4-truncate | fsx | PASS |  |
| ext4-open-unlink | fsx | PASS |  |
| ext4-delete | fsx | PASS |  |
| ext4-fsck-final | fsx | PASS |  |
| ext4-readonly | fsx | PASS |  |
| ext4-debugfs-oracle | fsx | PASS |  |
| ext4-sparse | fsx | PASS |  |
| ext4-htree | fsx | PASS |  |
| ext4-symlinks | fsx | PASS |  |
| ext4-cleanup | fsx | PASS |  |
| ext4-gdtcsum-mount | fsx | PASS |  |
| ext4-gdtcsum-readback | fsx | PASS |  |
| ext4-gdtcsum-fsck-after-write | fsx | PASS |  |
| ext4-gdtcsum-stress | fsx | PASS |  |
| ext4-gdtcsum-rename | fsx | PASS |  |
| ext4-gdtcsum-truncate | fsx | PASS |  |
| ext4-gdtcsum-open-unlink | fsx | PASS |  |
| ext4-gdtcsum-delete | fsx | PASS |  |
| ext4-gdtcsum-fsck-final | fsx | PASS |  |
| ext4-gdtcsum-readonly | fsx | PASS |  |
| ext4-gdtcsum-debugfs-oracle | fsx | PASS |  |
| ext4-gdtcsum-sparse | fsx | PASS |  |
| ext4-gdtcsum-htree | fsx | PASS |  |
| ext4-gdtcsum-symlinks | fsx | PASS |  |
| ext4-gdtcsum-cleanup | fsx | PASS |  |
| ext4-1k-mount | fsx | PASS |  |
| ext4-1k-readback | fsx | PASS |  |
| ext4-1k-fsck-after-write | fsx | PASS |  |
| ext4-1k-stress | fsx | PASS |  |
| ext4-1k-rename | fsx | PASS |  |
| ext4-1k-truncate | fsx | PASS |  |
| ext4-1k-open-unlink | fsx | PASS |  |
| ext4-1k-delete | fsx | PASS |  |
| ext4-1k-fsck-final | fsx | PASS |  |
| ext4-1k-readonly | fsx | PASS |  |
| ext4-1k-debugfs-oracle | fsx | PASS |  |
| ext4-1k-sparse | fsx | PASS |  |
| ext4-1k-htree | fsx | PASS |  |
| ext4-1k-symlinks | fsx | PASS |  |
| ext4-1k-cleanup | fsx | PASS |  |
| ntfs-4096-mount | fsx | PASS |  |
| ntfs-4096-readback | fsx | PASS |  |
| ntfs-4096-fsck-after-write | fsx | PASS |  |
| ntfs-4096-stress | fsx | PASS |  |
| ntfs-4096-rename | fsx | PASS |  |
| ntfs-4096-truncate | fsx | PASS |  |
| ntfs-4096-open-unlink | fsx | PASS |  |
| ntfs-4096-delete | fsx | PASS |  |
| ntfs-4096-fsck-final | fsx | PASS |  |
| ntfs-4096-readonly | fsx | PASS |  |
| ntfs-4096-ntfscat-oracle | fsx | PASS |  |
| ntfs-4096-ntfscp-oracle | fsx | PASS |  |
| ntfs-4096-sparse | fsx | PASS |  |
| ntfs-4096-index | fsx | PASS |  |
| ntfs-4096-cleanup | fsx | PASS |  |
| ntfs-512-mount | fsx | PASS |  |
| ntfs-512-readback | fsx | PASS |  |
| ntfs-512-fsck-after-write | fsx | PASS |  |
| ntfs-512-stress | fsx | PASS |  |
| ntfs-512-rename | fsx | PASS |  |
| ntfs-512-truncate | fsx | PASS |  |
| ntfs-512-open-unlink | fsx | PASS |  |
| ntfs-512-delete | fsx | PASS |  |
| ntfs-512-fsck-final | fsx | PASS |  |
| ntfs-512-readonly | fsx | PASS |  |
| ntfs-512-ntfscat-oracle | fsx | PASS |  |
| ntfs-512-ntfscp-oracle | fsx | PASS |  |
| ntfs-512-sparse | fsx | PASS |  |
| ntfs-512-index | fsx | PASS |  |
| ntfs-512-cleanup | fsx | PASS |  |
| ntfs-65536-mount | fsx | PASS |  |
| ntfs-65536-readback | fsx | PASS |  |
| ntfs-65536-fsck-after-write | fsx | PASS |  |
| ntfs-65536-stress | fsx | PASS |  |
| ntfs-65536-rename | fsx | PASS |  |
| ntfs-65536-truncate | fsx | PASS |  |
| ntfs-65536-open-unlink | fsx | PASS |  |
| ntfs-65536-delete | fsx | PASS |  |
| ntfs-65536-fsck-final | fsx | PASS |  |
| ntfs-65536-readonly | fsx | PASS |  |
| ntfs-65536-ntfscat-oracle | fsx | PASS |  |
| ntfs-65536-ntfscp-oracle | fsx | PASS |  |
| ntfs-65536-sparse | fsx | PASS |  |
| ntfs-65536-index | fsx | PASS |  |
| ntfs-65536-cleanup | fsx | PASS |  |
| ntfs-lznt1 | fsx | PASS |  |
| fork_returns_child_pid@smp1 | process | PASS |  |
| fork_child_exit_status@smp1 | process | PASS |  |
| cow_child_sees_its_writes@smp1 | process | PASS |  |
| cow_parent_memory_intact@smp1 | process | PASS |  |
| cow_parent_write_after_exit@smp1 | process | PASS |  |
| fork_exit_releases_memory@smp1 | process | PASS |  |
| exec_replaces_image@smp1 | process | PASS |  |
| execvp_path_search@smp1 | process | PASS |  |
| exec_failure_returns@smp1 | process | PASS |  |
| handler_runs@smp1 | process | PASS |  |
| siginfo_delivered@smp1 | process | PASS |  |
| blocked_signal_pending_then_delivered@smp1 | process | PASS |  |
| ignored_signal_discarded@smp1 | process | PASS |  |
| sigkill_not_catchable@smp1 | process | PASS |  |
| kill_sig0_probe@smp1 | process | PASS |  |
| fpu_state_preserved@smp1 | process | PASS |  |
| segv_handler_and_siglongjmp@smp1 | process | PASS |  |
| segv_default_terminates@smp1 | process | PASS |  |
| sigterm_default_terminates@smp1 | process | PASS |  |
| sigkill_terminates@smp1 | process | PASS |  |
| abort_raises_sigabrt@smp1 | process | PASS |  |
| sigpipe_default_terminates@smp1 | process | PASS |  |
| sigpipe_ignored_gives_epipe@smp1 | process | PASS |  |
| stop_reported_by_waitpid@smp1 | process | PASS |  |
| stop_reported_once@smp1 | process | PASS |  |
| stopped_process_does_not_run@smp1 | process | PASS |  |
| continue_reported@smp1 | process | PASS |  |
| read_restarts_after_stop@smp1 | process | PASS |  |
| sigkill_ends_stopped_process@smp1 | process | PASS |  |
| sleep_keeps_deadline_after_stop@smp1 | process | PASS |  |
| setpgid_joins_group@smp1 | process | PASS |  |
| setpgid_rejects_foreign_group@smp1 | process | PASS |  |
| waitpid_group_filter@smp1 | process | PASS |  |
| killpg_reaches_every_member@smp1 | process | PASS |  |
| setsid_and_orphaned_group@smp1 | process | PASS |  |
| pty_open@smp1 | process | PASS |  |
| terminal_foreground_background@smp1 | process | PASS |  |
| terminal_hangup_sighup@smp1 | process | PASS |  |
| alarm_cancel_returns_rest@smp1 | process | PASS |  |
| alarm_interrupts_sleep@smp1 | process | PASS |  |
| itimer_repeats@smp1 | process | PASS |  |
| sigalrm_default_terminates@smp1 | process | PASS |  |
| sa_restart_resumes_read@smp1 | process | PASS |  |
| pipe2_cloexec@smp1 | process | PASS |  |
| fcntl_dupfd@smp1 | process | PASS |  |
| exec_closes_cloexec_only@smp1 | process | PASS |  |
| fork_and_parent_keep_cloexec@smp1 | process | PASS |  |
| fcntl_nonblock@smp1 | process | PASS |  |
| fcntl_bad_fd@smp1 | process | PASS |  |
| poll_writable_and_ignored@smp1 | process | PASS |  |
| poll_timeout@smp1 | process | PASS |  |
| poll_wakes_on_data@smp1 | process | PASS |  |
| poll_hangup@smp1 | process | PASS |  |
| poll_nval@smp1 | process | PASS |  |
| select_timeout_and_ready@smp1 | process | PASS |  |
| poll_eintr@smp1 | process | PASS |  |
| blocking_read_eintr@smp1 | process | PASS |  |
| sigsuspend_waits_and_restores_mask@smp1 | process | PASS |  |
| sigchld_on_child_exit@smp1 | process | PASS |  |
| aslr_stack_and_heap_differ@smp1 | process | PASS |  |
| aslr_code_static@smp1 | process | PASS |  |
| fork_keeps_layout@smp1 | process | PASS |  |
| affinity_pins_thread@smp1 | process | PASS |  |
| affinity_rejects_empty_mask@smp1 | process | PASS |  |
| getrandom@smp1 | process | PASS |  |
| port_create_named@smp1 | process | PASS |  |
| port_name_unique@smp1 | process | PASS |  |
| port_nowait_empty@smp1 | process | PASS |  |
| port_timeout@smp1 | process | PASS |  |
| port_message_and_sender_pid@smp1 | process | PASS |  |
| shm_shared_between_processes@smp1 | process | PASS |  |
| shm_grant_required_and_child_ok@smp1 | process | PASS |  |
| port_dies_with_owner@smp1 | process | PASS |  |
| port_message_size_limit@smp1 | process | PASS |  |
| port_full_queue_eagain@smp1 | process | PASS |  |
| port_destroy@smp1 | process | PASS |  |
| root_sets_setuid_bit@smp1 | process | PASS |  |
| unprivileged_user_restricted@smp1 | process | PASS |  |
| root_cleans_up@smp1 | process | PASS |  |
| proc_meminfo@smp1 | process | PASS |  |
| proc_pid_status@smp1 | process | PASS |  |
| proc_rss_counted@smp1 | process | PASS |  |
| proc_self@smp1 | process | PASS |  |
| proc_maps@smp1 | process | PASS |  |
| proc_read_only@smp1 | process | PASS |  |
| proc_missing_pid@smp1 | process | PASS |  |
| proc_readdir@smp1 | process | PASS |  |
| mmap_file_setup@smp1 | process | PASS |  |
| mmap_private_contents@smp1 | process | PASS |  |
| mmap_private_not_written@smp1 | process | PASS |  |
| mmap_offset@smp1 | process | PASS |  |
| mmap_bad_offset@smp1 | process | PASS |  |
| mmap_shared_msync@smp1 | process | PASS |  |
| mmap_shared_munmap_writeback@smp1 | process | PASS |  |
| mmap_shared_exit_writeback@smp1 | process | PASS |  |
| mmap_shared_needs_rdwr@smp1 | process | PASS |  |
| mmap_shared_read_only@smp1 | process | PASS |  |
| mmap_bad_fd@smp1 | process | PASS |  |
| mmap_anonymous_fixed@smp1 | process | PASS |  |
| unix_socketpair_stream@smp1 | process | PASS |  |
| unix_poll@smp1 | process | PASS |  |
| unix_nonblock@smp1 | process | PASS |  |
| unix_shutdown_eof@smp1 | process | PASS |  |
| unix_epipe@smp1 | process | PASS |  |
| unix_large_transfer@smp1 | process | PASS |  |
| unix_bind_listen@smp1 | process | PASS |  |
| unix_addr_in_use@smp1 | process | PASS |  |
| unix_getsockname@smp1 | process | PASS |  |
| unix_accept_exchange@smp1 | process | PASS |  |
| unix_peer_closed_eof@smp1 | process | PASS |  |
| unix_connect_refused@smp1 | process | PASS |  |
| unix_rebind_after_close@smp1 | process | PASS |  |
| unix_dgram@smp1 | process | PASS |  |
| unix_dgram_no_dest@smp1 | process | PASS |  |
| unix_bad_family@smp1 | process | PASS |  |
| epoll_create@smp1 | process | PASS |  |
| epoll_ctl_add@smp1 | process | PASS |  |
| epoll_ctl_exists@smp1 | process | PASS |  |
| epoll_ctl_self@smp1 | process | PASS |  |
| epoll_idle@smp1 | process | PASS |  |
| epoll_ready@smp1 | process | PASS |  |
| epoll_level_triggered@smp1 | process | PASS |  |
| epoll_wakes@smp1 | process | PASS |  |
| epoll_oneshot@smp1 | process | PASS |  |
| epoll_edge_triggered@smp1 | process | PASS |  |
| epoll_hup@smp1 | process | PASS |  |
| epoll_ctl_del@smp1 | process | PASS |  |
| epoll_close_removes@smp1 | process | PASS |  |
| epoll_pollable@smp1 | process | PASS |  |
| epoll_bad_fd@smp1 | process | PASS |  |
| ipv6_text_forms@smp1 | process | PASS |  |
| ipv6_text_rejects@smp1 | process | PASS |  |
| ipv6_link_local@smp1 | process | PASS |  |
| ipv6_slaac@smp1 | process | PASS |  |
| ipv6_ping6@smp1 | process | PASS |  |
| ipv6_ping6_timeout@smp1 | process | PASS |  |
| oom_kills_largest@smp1 | process | PASS |  |
| oom_memory_returned@smp1 | process | PASS |  |
| pmm_alloc_free | kernel | PASS |  |
| pmm_contiguous | kernel | PASS |  |
| pmm_low_and_high_memory | kernel | PASS |  |
| pmm_exhaustion | kernel | PASS |  |
| vmm_map_translate | kernel | PASS |  |
| vmm_user_space_lifecycle | kernel | PASS |  |
| heap_stress | kernel | PASS |  |
| heap_aligned_realloc | kernel | PASS |  |
| format_strings | kernel | PASS |  |
| timer_ticks | kernel | PASS |  |
| smep_smap_enforced | kernel | PASS |  |
| aslr_layouts_differ | kernel | PASS |  |
| sched_per_cpu_balance_and_affinity | kernel | PASS |  |
| ata_dma_io | kernel | PASS |  |
| ahci_io | kernel | PASS |  |
| usb_msc_io | kernel | PASS |  |
| platform_interrupts_and_timers | kernel | PASS |  |
| e1000e_linux_driver | kernel | PASS |  |
| usb_hub_and_hid_enumeration | kernel | PASS |  |
| usb_hid_reports | kernel | PASS |  |
| block_dma_map | kernel | PASS |  |
| virtio_blk_parallel | kernel | PASS |  |
| virtio_blk_io | kernel | PASS |  |
| virtio_net_present | kernel | PASS |  |
| vfs_path_resolve | kernel | PASS |  |
| vfs_file_rw | kernel | PASS |  |
| vfs_directories | kernel | PASS |  |
| vfs_pipe | kernel | PASS |  |
| vfs_persistence_counter | kernel | PASS |  |
| fsx_volumes | kernel | PASS |  |
| mosfs_writeback_and_journal | kernel | PASS |  |
| gui_user_compositor | kernel | PASS |  |
| net_dhcp_and_ping | kernel | PASS |  |
| sched_mutex_threads | kernel | PASS |  |
| sched_sleep | kernel | PASS |  |
| sched_semaphore_timeout | kernel | PASS |  |
| sched_condvar | kernel | PASS |  |
| user_process_from_disk | kernel | PASS |  |
| user_fault_kills_process | kernel | PASS |  |
| user_cxx_runtime | kernel | PASS |  |
| user_fork_exec_signals | kernel | PASS |  |
| boot-smp1 | boot | PASS | 23.8s |
| fork_returns_child_pid@smp4 | process | PASS |  |
| fork_child_exit_status@smp4 | process | PASS |  |
| cow_child_sees_its_writes@smp4 | process | PASS |  |
| cow_parent_memory_intact@smp4 | process | PASS |  |
| cow_parent_write_after_exit@smp4 | process | PASS |  |
| fork_exit_releases_memory@smp4 | process | PASS |  |
| exec_replaces_image@smp4 | process | PASS |  |
| execvp_path_search@smp4 | process | PASS |  |
| exec_failure_returns@smp4 | process | PASS |  |
| handler_runs@smp4 | process | PASS |  |
| siginfo_delivered@smp4 | process | PASS |  |
| blocked_signal_pending_then_delivered@smp4 | process | PASS |  |
| ignored_signal_discarded@smp4 | process | PASS |  |
| sigkill_not_catchable@smp4 | process | PASS |  |
| kill_sig0_probe@smp4 | process | PASS |  |
| fpu_state_preserved@smp4 | process | PASS |  |
| segv_handler_and_siglongjmp@smp4 | process | PASS |  |
| segv_default_terminates@smp4 | process | PASS |  |
| sigterm_default_terminates@smp4 | process | PASS |  |
| sigkill_terminates@smp4 | process | PASS |  |
| abort_raises_sigabrt@smp4 | process | PASS |  |
| sigpipe_default_terminates@smp4 | process | PASS |  |
| sigpipe_ignored_gives_epipe@smp4 | process | PASS |  |
| stop_reported_by_waitpid@smp4 | process | PASS |  |
| stop_reported_once@smp4 | process | PASS |  |
| stopped_process_does_not_run@smp4 | process | PASS |  |
| continue_reported@smp4 | process | PASS |  |
| read_restarts_after_stop@smp4 | process | PASS |  |
| sigkill_ends_stopped_process@smp4 | process | PASS |  |
| sleep_keeps_deadline_after_stop@smp4 | process | PASS |  |
| setpgid_joins_group@smp4 | process | PASS |  |
| setpgid_rejects_foreign_group@smp4 | process | PASS |  |
| waitpid_group_filter@smp4 | process | PASS |  |
| killpg_reaches_every_member@smp4 | process | PASS |  |
| setsid_and_orphaned_group@smp4 | process | PASS |  |
| pty_open@smp4 | process | PASS |  |
| terminal_foreground_background@smp4 | process | PASS |  |
| terminal_hangup_sighup@smp4 | process | PASS |  |
| alarm_cancel_returns_rest@smp4 | process | PASS |  |
| alarm_interrupts_sleep@smp4 | process | PASS |  |
| itimer_repeats@smp4 | process | PASS |  |
| sigalrm_default_terminates@smp4 | process | PASS |  |
| sa_restart_resumes_read@smp4 | process | PASS |  |
| pipe2_cloexec@smp4 | process | PASS |  |
| fcntl_dupfd@smp4 | process | PASS |  |
| exec_closes_cloexec_only@smp4 | process | PASS |  |
| fork_and_parent_keep_cloexec@smp4 | process | PASS |  |
| fcntl_nonblock@smp4 | process | PASS |  |
| fcntl_bad_fd@smp4 | process | PASS |  |
| poll_writable_and_ignored@smp4 | process | PASS |  |
| poll_timeout@smp4 | process | PASS |  |
| poll_wakes_on_data@smp4 | process | PASS |  |
| poll_hangup@smp4 | process | PASS |  |
| poll_nval@smp4 | process | PASS |  |
| select_timeout_and_ready@smp4 | process | PASS |  |
| poll_eintr@smp4 | process | PASS |  |
| blocking_read_eintr@smp4 | process | PASS |  |
| sigsuspend_waits_and_restores_mask@smp4 | process | PASS |  |
| sigchld_on_child_exit@smp4 | process | PASS |  |
| aslr_stack_and_heap_differ@smp4 | process | PASS |  |
| aslr_code_static@smp4 | process | PASS |  |
| fork_keeps_layout@smp4 | process | PASS |  |
| affinity_pins_thread@smp4 | process | PASS |  |
| affinity_rejects_empty_mask@smp4 | process | PASS |  |
| getrandom@smp4 | process | PASS |  |
| port_create_named@smp4 | process | PASS |  |
| port_name_unique@smp4 | process | PASS |  |
| port_nowait_empty@smp4 | process | PASS |  |
| port_timeout@smp4 | process | PASS |  |
| port_message_and_sender_pid@smp4 | process | PASS |  |
| shm_shared_between_processes@smp4 | process | PASS |  |
| shm_grant_required_and_child_ok@smp4 | process | PASS |  |
| port_dies_with_owner@smp4 | process | PASS |  |
| port_message_size_limit@smp4 | process | PASS |  |
| port_full_queue_eagain@smp4 | process | PASS |  |
| port_destroy@smp4 | process | PASS |  |
| root_sets_setuid_bit@smp4 | process | PASS |  |
| unprivileged_user_restricted@smp4 | process | PASS |  |
| root_cleans_up@smp4 | process | PASS |  |
| proc_meminfo@smp4 | process | PASS |  |
| proc_pid_status@smp4 | process | PASS |  |
| proc_rss_counted@smp4 | process | PASS |  |
| proc_self@smp4 | process | PASS |  |
| proc_maps@smp4 | process | PASS |  |
| proc_read_only@smp4 | process | PASS |  |
| proc_missing_pid@smp4 | process | PASS |  |
| proc_readdir@smp4 | process | PASS |  |
| mmap_file_setup@smp4 | process | PASS |  |
| mmap_private_contents@smp4 | process | PASS |  |
| mmap_private_not_written@smp4 | process | PASS |  |
| mmap_offset@smp4 | process | PASS |  |
| mmap_bad_offset@smp4 | process | PASS |  |
| mmap_shared_msync@smp4 | process | PASS |  |
| mmap_shared_munmap_writeback@smp4 | process | PASS |  |
| mmap_shared_exit_writeback@smp4 | process | PASS |  |
| mmap_shared_needs_rdwr@smp4 | process | PASS |  |
| mmap_shared_read_only@smp4 | process | PASS |  |
| mmap_bad_fd@smp4 | process | PASS |  |
| mmap_anonymous_fixed@smp4 | process | PASS |  |
| unix_socketpair_stream@smp4 | process | PASS |  |
| unix_poll@smp4 | process | PASS |  |
| unix_nonblock@smp4 | process | PASS |  |
| unix_shutdown_eof@smp4 | process | PASS |  |
| unix_epipe@smp4 | process | PASS |  |
| unix_large_transfer@smp4 | process | PASS |  |
| unix_bind_listen@smp4 | process | PASS |  |
| unix_addr_in_use@smp4 | process | PASS |  |
| unix_getsockname@smp4 | process | PASS |  |
| unix_accept_exchange@smp4 | process | PASS |  |
| unix_peer_closed_eof@smp4 | process | PASS |  |
| unix_connect_refused@smp4 | process | PASS |  |
| unix_rebind_after_close@smp4 | process | PASS |  |
| unix_dgram@smp4 | process | PASS |  |
| unix_dgram_no_dest@smp4 | process | PASS |  |
| unix_bad_family@smp4 | process | PASS |  |
| epoll_create@smp4 | process | PASS |  |
| epoll_ctl_add@smp4 | process | PASS |  |
| epoll_ctl_exists@smp4 | process | PASS |  |
| epoll_ctl_self@smp4 | process | PASS |  |
| epoll_idle@smp4 | process | PASS |  |
| epoll_ready@smp4 | process | PASS |  |
| epoll_level_triggered@smp4 | process | PASS |  |
| epoll_wakes@smp4 | process | PASS |  |
| epoll_oneshot@smp4 | process | PASS |  |
| epoll_edge_triggered@smp4 | process | PASS |  |
| epoll_hup@smp4 | process | PASS |  |
| epoll_ctl_del@smp4 | process | PASS |  |
| epoll_close_removes@smp4 | process | PASS |  |
| epoll_pollable@smp4 | process | PASS |  |
| epoll_bad_fd@smp4 | process | PASS |  |
| ipv6_text_forms@smp4 | process | PASS |  |
| ipv6_text_rejects@smp4 | process | PASS |  |
| ipv6_link_local@smp4 | process | PASS |  |
| ipv6_slaac@smp4 | process | PASS |  |
| ipv6_ping6@smp4 | process | PASS |  |
| ipv6_ping6_timeout@smp4 | process | PASS |  |
| oom_kills_largest@smp4 | process | PASS |  |
| oom_memory_returned@smp4 | process | PASS |  |
| pmm_alloc_free | kernel | PASS |  |
| pmm_contiguous | kernel | PASS |  |
| pmm_low_and_high_memory | kernel | PASS |  |
| pmm_exhaustion | kernel | PASS |  |
| vmm_map_translate | kernel | PASS |  |
| vmm_user_space_lifecycle | kernel | PASS |  |
| heap_stress | kernel | PASS |  |
| heap_aligned_realloc | kernel | PASS |  |
| format_strings | kernel | PASS |  |
| timer_ticks | kernel | PASS |  |
| smep_smap_enforced | kernel | PASS |  |
| aslr_layouts_differ | kernel | PASS |  |
| sched_per_cpu_balance_and_affinity | kernel | PASS |  |
| ata_dma_io | kernel | PASS |  |
| ahci_io | kernel | PASS |  |
| usb_msc_io | kernel | PASS |  |
| platform_interrupts_and_timers | kernel | PASS |  |
| e1000e_linux_driver | kernel | PASS |  |
| usb_hub_and_hid_enumeration | kernel | PASS |  |
| usb_hid_reports | kernel | PASS |  |
| block_dma_map | kernel | PASS |  |
| virtio_blk_parallel | kernel | PASS |  |
| virtio_blk_io | kernel | PASS |  |
| virtio_net_present | kernel | PASS |  |
| vfs_path_resolve | kernel | PASS |  |
| vfs_file_rw | kernel | PASS |  |
| vfs_directories | kernel | PASS |  |
| vfs_pipe | kernel | PASS |  |
| vfs_persistence_counter | kernel | PASS |  |
| fsx_volumes | kernel | PASS |  |
| mosfs_writeback_and_journal | kernel | PASS |  |
| gui_user_compositor | kernel | PASS |  |
| net_dhcp_and_ping | kernel | PASS |  |
| sched_mutex_threads | kernel | PASS |  |
| sched_sleep | kernel | PASS |  |
| sched_semaphore_timeout | kernel | PASS |  |
| sched_condvar | kernel | PASS |  |
| user_process_from_disk | kernel | PASS |  |
| user_fault_kills_process | kernel | PASS |  |
| user_cxx_runtime | kernel | PASS |  |
| user_fork_exec_signals | kernel | PASS |  |
| boot-smp4 | boot | PASS | 20.7s |
| virtio_blk_parallel@virtio | kernel | PASS |  |
| virtio_blk_io@virtio | kernel | PASS |  |
| virtio_net_present@virtio | kernel | PASS |  |
| boot-virtio | boot | PASS | 15.0s |
| ahci_io@ahci | kernel | PASS |  |
| boot-ahci | boot | PASS | 14.9s |
| disk_persistence_reboot_pc | fs | PASS | smp1, smp4, virtio, ahci: boot counts [1, 2, 3, 4] |
| e1000e_linux_driver@e1000e | kernel | PASS |  |
| boot-e1000e | boot | PASS | 24.7s |
| boot-q35 | boot | PASS | 21.2s |
| fsx_kernel_volumes | fsx | PASS | 3 of 3 volumes tested in MOS |
| fsx_written_by_mos_fat | fsx | PASS |  |
| fsx_written_by_mos_ext | fsx | PASS |  |
| fsx_written_by_mos_ntfs | fsx | PASS |  |
| disk_persistence_reboot_q35 | fs | PASS | e1000e, q35: boot counts [1, 2] |
| boot-uefi | boot | PASS | 42.4s |
| boot-laptop | boot | PASS | 18.3s |
| disk_persistence_reboot_uefi | fs | PASS | uefi, laptop: boot counts [1, 2] |
| boot-ramdisk | boot | PASS | 15.6s |
| boot-nvme | boot | PASS | 16.5s |
| boot-nvme-reboot | boot | PASS | 14.8s |
| disk_persistence_reboot_nvme | fs | PASS | nvme, nvme-reboot: boot counts [1, 2] |
| boot-big | boot | PASS | 70.2s |
| console_login_root | accounts | PASS |  |
| shell_prompt | shell | PASS |  |
| sh: echo hello-from-mos | shell | PASS |  |
| sh: cd /tmp; pwd | shell | PASS |  |
| sh: echo 'line one' > a.txt; echo two >> a.txt; cat a.txt | shell | PASS |  |
| sh: cat a.txt | grep two | wc | shell | PASS |  |
| sh: mkdir -p d1/d2; cp a.txt d1/d2/b.txt; ls d1/d2 | shell | PASS |  |
| sh: mv d1/d2/b.txt c.txt; cat c.txt | head -n 1 | shell | PASS |  |
| sh: rm -r d1; ls | shell | PASS |  |
| sh: export GREETING=hi; echo "$GREETING there" $? | shell | PASS |  |
| sh: nosuchcmd | shell | PASS |  |
| sh: uname -a | shell | PASS |  |
| sh: cpuinfo | shell | PASS |  |
| sh: free | shell | PASS |  |
| sh: dmesg | head -n 2 | shell | PASS |  |
| sh: ps | shell | PASS |  |
| sh: cat /proc/version | shell | PASS |  |
| sh: grep MemTotal /proc/meminfo | shell | PASS |  |
| sh: grep proc /proc/mounts | shell | PASS |  |
| sh: grep -c processor /proc/cpuinfo | shell | PASS |  |
| sh: head -n 1 /proc/self/status | shell | PASS |  |
| sh: grep stack /proc/self/maps | shell | PASS |  |
| sh: ls /proc | shell | PASS |  |
| sh: grep PPid /proc/1/status | shell | PASS |  |
| sh: export MOS_TEST=1; utest hello > /tmp/u.log; grep -c FAIL /tmp/u.log | shell | PASS |  |
| sh: ptest > /tmp/p.log; grep -c FAIL /tmp/p.log | shell | PASS |  |
| sh: kill -l | shell | PASS |  |
| sh: id | shell | PASS |  |
| sh: ls -l /etc/shadow | shell | PASS |  |
| sh: su user -c id | shell | PASS |  |
| sh: su user -c 'cat /etc/shadow' | shell | PASS |  |
| sh: passwd user | shell | PASS |  |
| sh: login | shell | PASS |  |
| sh: whoami; cat /etc/shadow | shell | PASS |  |
| sh: su -c id | shell | PASS |  |
| sh: su -c id | shell | PASS |  |
| sh: exit | shell | PASS |  |
| sh: sleep 25 | shell | PASS |  |
| sh: echo status=$? | shell | PASS |  |
| sh: sleep 300 | shell | PASS |  |
| sh: echo status=$?; ps | grep sleep | shell | PASS |  |
| sh: bg | shell | PASS |  |
| sh: jobs | shell | PASS |  |
| sh: fg %1 | shell | PASS |  |
| sh: echo status=$? | shell | PASS |  |
| sh: sleep 300 | cat & | shell | PASS |  |
| sh: kill %1; wait; echo waited=$? | shell | PASS |  |
| sh: jobs; echo none=$? | shell | PASS |  |
| sh: cat & | shell | PASS |  |
| sh: sleep 1; jobs | shell | PASS |  |
| sh: kill -KILL %1; sleep 1; echo gone=$? | shell | PASS |  |
| sh: sleep 1 & echo first; wait; echo second=$? | shell | PASS |  |
| sh: hello a b | shell | PASS |  |
| sh: hellocpp | shell | PASS |  |
| sh: threads | shell | PASS |  |
| sh: process | shell | PASS |  |
| sh: fileio | shell | PASS |  |
| sh: memory | shell | PASS |  |
| sh: ifconfig | shell | PASS |  |
| sh: ping -c 2 10.0.2.2 | shell | PASS |  |
| sh: ifconfig | shell | PASS |  |
| sh: ping6 -c 2 fec0::2 | shell | PASS |  |
| sh: nslookup mos.test 10.0.2.2:15353 | shell | PASS |  |
| sh: echo hello-tcp | nc 10.0.2.2 17777 | shell | PASS |  |
| sh: udpsend 10.0.2.2 17778 hi-udp | shell | PASS |  |
| sh: tcp_client 10.0.2.2 17777 sdk-tcp | shell | PASS |  |
| sh: udp_echo client 10.0.2.2 17778 sdk-udp | shell | PASS |  |
| sh: nc 10.0.2.2 17777 < /bin/sh > /tmp/sh.copy; cmp /bin/sh /tmp/sh.copy | shell | PASS |  |
| sh: nc -l 7 -e & | shell | PASS |  |
| tcp_inbound_hostfwd | net | PASS | b'inbound-test' |
| shell_poweroff | shell | PASS | qemu exit 1 |
| acpi_reboot | shell | PASS |  |
| acpi_power_button | shell | PASS |  |
| crash_host_recovery_1 | fs | PASS | cut after 0.5s: mosfs: journal replayed 40 transaction(s), 0 problem(s) |
| crash_boot_after_cut_1 | fs | PASS | MOS: replayed 40 transaction(s), check 0 problem(s) |
| crash_host_recovery_2 | fs | PASS | cut after 1.5s: mosfs: journal replayed 39 transaction(s), 0 problem(s) |
| crash_boot_after_cut_2 | fs | PASS | MOS: replayed 39 transaction(s), check 0 problem(s) |
| crash_host_recovery_3 | fs | PASS | cut after 3.0s: mosfs: journal replayed 39 transaction(s), 0 problem(s) |
| crash_boot_after_cut_3 | fs | PASS | MOS: replayed 39 transaction(s), check 0 problem(s) |
| crash_host_recovery_4 | fs | PASS | cut after 6.5s: mosfs: journal replayed 0 transaction(s), 0 problem(s) |
| crash_boot_after_cut_4 | fs | PASS | MOS: replayed 0 transaction(s), check 0 problem(s) |

**703 passed, 0 failed**
