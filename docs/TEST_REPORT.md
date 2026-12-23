# MOS test report

Generated 2026-12-24 02:46:22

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
| boot-smp1 | boot | PASS | 27.3s |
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
| boot-smp4 | boot | PASS | 35.4s |
| virtio_blk_parallel@virtio | kernel | PASS |  |
| virtio_blk_io@virtio | kernel | PASS |  |
| virtio_net_present@virtio | kernel | PASS |  |
| boot-virtio | boot | PASS | 21.8s |
| ahci_io@ahci | kernel | PASS |  |
| boot-ahci | boot | PASS | 22.8s |
| disk_persistence_reboot_pc | fs | PASS | smp1, smp4, virtio, ahci: boot counts [1, 2, 3, 4] |
| e1000e_linux_driver@e1000e | kernel | PASS |  |
| boot-e1000e | boot | PASS | 29.0s |
| boot-q35 | boot | PASS | 23.5s |
| disk_persistence_reboot_q35 | fs | PASS | e1000e, q35: boot counts [1, 2] |
| boot-uefi | boot | PASS | 66.8s |
| boot-laptop | boot | PASS | 39.0s |
| disk_persistence_reboot_uefi | fs | PASS | uefi, laptop: boot counts [1, 2] |
| boot-ramdisk | boot | PASS | 37.2s |
| boot-big | boot | PASS | 90.9s |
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
| sh: nslookup mos.test 10.0.2.2:15353 | shell | PASS |  |
| sh: echo hello-tcp | nc 10.0.2.2 17777 | shell | PASS |  |
| sh: udpsend 10.0.2.2 17778 hi-udp | shell | PASS |  |
| sh: tcp_client 10.0.2.2 17777 sdk-tcp | shell | PASS |  |
| sh: udp_echo client 10.0.2.2 17778 sdk-udp | shell | PASS |  |
| sh: nc 10.0.2.2 17777 < /bin/sh > /tmp/sh.copy; cmp /bin/sh /tmp/sh.copy | shell | PASS |  |
| sh: nc -l 7 -e & | shell | PASS |  |
| tcp_inbound_hostfwd | net | PASS | b'inbound-test' |
| shell_poweroff | shell | PASS | qemu exit 1 |
| crash_host_recovery_1 | fs | PASS | cut after 0.5s: mosfs: journal replayed 24 transaction(s), 0 problem(s) |
| crash_boot_after_cut_1 | fs | PASS | MOS: replayed 24 transaction(s), check 0 problem(s) |
| crash_host_recovery_2 | fs | PASS | cut after 1.5s: mosfs: journal replayed 19 transaction(s), 0 problem(s) |
| crash_boot_after_cut_2 | fs | PASS | MOS: replayed 19 transaction(s), check 0 problem(s) |
| crash_host_recovery_3 | fs | PASS | cut after 3.0s: mosfs: journal replayed 38 transaction(s), 0 problem(s) |
| crash_boot_after_cut_3 | fs | PASS | MOS: replayed 38 transaction(s), check 0 problem(s) |
| crash_host_recovery_4 | fs | PASS | cut after 6.5s: mosfs: journal replayed 0 transaction(s), 0 problem(s) |
| crash_boot_after_cut_4 | fs | PASS | MOS: replayed 0 transaction(s), check 0 problem(s) |

**376 passed, 0 failed**
