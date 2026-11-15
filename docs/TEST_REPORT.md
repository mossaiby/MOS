# MOS test report

Generated 2026-11-15 07:55:22

| Test | Subsystem | Result | Details |
|---|---|---|---|
| format_mixed | common | PASS |  |
| format_truncate | common | PASS |  |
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
| pmm_alloc_free | kernel | PASS |  |
| pmm_contiguous | kernel | PASS |  |
| vmm_map_translate | kernel | PASS |  |
| vmm_user_space_lifecycle | kernel | PASS |  |
| heap_stress | kernel | PASS |  |
| heap_aligned_realloc | kernel | PASS |  |
| format_strings | kernel | PASS |  |
| timer_ticks | kernel | PASS |  |
| ata_dma_io | kernel | PASS |  |
| ahci_io | kernel | PASS |  |
| usb_uhci_hid_enumeration | kernel | PASS |  |
| virtio_blk_io | kernel | PASS |  |
| virtio_net_present | kernel | PASS |  |
| vfs_path_resolve | kernel | PASS |  |
| vfs_file_rw | kernel | PASS |  |
| vfs_directories | kernel | PASS |  |
| vfs_pipe | kernel | PASS |  |
| vfs_persistence_counter | kernel | PASS |  |
| gui_window_input_and_compositing | kernel | PASS |  |
| net_dhcp_and_ping | kernel | PASS |  |
| sched_mutex_threads | kernel | PASS |  |
| sched_sleep | kernel | PASS |  |
| sched_semaphore_timeout | kernel | PASS |  |
| sched_condvar | kernel | PASS |  |
| user_process_from_disk | kernel | PASS |  |
| user_fault_kills_process | kernel | PASS |  |
| user_cxx_runtime | kernel | PASS |  |
| boot-smp1 | boot | PASS | 3.4s |
| pmm_alloc_free | kernel | PASS |  |
| pmm_contiguous | kernel | PASS |  |
| vmm_map_translate | kernel | PASS |  |
| vmm_user_space_lifecycle | kernel | PASS |  |
| heap_stress | kernel | PASS |  |
| heap_aligned_realloc | kernel | PASS |  |
| format_strings | kernel | PASS |  |
| timer_ticks | kernel | PASS |  |
| ata_dma_io | kernel | PASS |  |
| ahci_io | kernel | PASS |  |
| usb_uhci_hid_enumeration | kernel | PASS |  |
| virtio_blk_io | kernel | PASS |  |
| virtio_net_present | kernel | PASS |  |
| vfs_path_resolve | kernel | PASS |  |
| vfs_file_rw | kernel | PASS |  |
| vfs_directories | kernel | PASS |  |
| vfs_pipe | kernel | PASS |  |
| vfs_persistence_counter | kernel | PASS |  |
| gui_window_input_and_compositing | kernel | PASS |  |
| net_dhcp_and_ping | kernel | PASS |  |
| sched_mutex_threads | kernel | PASS |  |
| sched_sleep | kernel | PASS |  |
| sched_semaphore_timeout | kernel | PASS |  |
| sched_condvar | kernel | PASS |  |
| user_process_from_disk | kernel | PASS |  |
| user_fault_kills_process | kernel | PASS |  |
| user_cxx_runtime | kernel | PASS |  |
| boot-smp4 | boot | PASS | 3.3s |
| virtio_blk_io@virtio | kernel | PASS |  |
| virtio_net_present@virtio | kernel | PASS |  |
| boot-virtio | boot | PASS | 2.5s |
| ahci_io@ahci | kernel | PASS |  |
| boot-ahci | boot | PASS | 3.0s |
| boot-q35 | boot | PASS | 2.9s |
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
| sh: ps | shell | PASS |  |
| sh: export MOS_TEST=1; utest hello > /tmp/u.log; grep -c FAIL /tmp/u.log | shell | PASS |  |
| sh: hello a b | shell | PASS |  |
| sh: hellocpp | shell | PASS |  |
| sh: threads | shell | PASS |  |
| sh: process | shell | PASS |  |
| sh: files | shell | PASS |  |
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
| disk_persistence_reboot | fs | PASS | boot counts [6, 7, 8, 9, 10] |

**123 passed, 0 failed**
