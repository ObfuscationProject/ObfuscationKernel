# First unmodified network driver in liblinux

`virtio_net.c` of Linux 6.18.68 builds unchanged with the independent MIT
runtime in the [liblinux repository](https://github.com/ObfuscationProject/liblinux).
The result is about 80 KiB. That repository tests it against a model of
this supervisor. `--liblinux_driver=FILE` runs it in the
[network domain](liblinux.md). The Linux tree stays external.
See the [porting order](../design/LIBLINUX_PORTING.md).

This inventory was written before that work and is kept as the list of
interfaces to check for the next driver. It is an estimate from the owner's design, the independent
review and public interface documentation. It is **not** a preprocessor,
object or link-map inventory. It includes macros, inline APIs and types
likely to be needed even for code paths that will be turned off. Some
names depend on the selected configuration. No Linux implementation or
generated header was used to construct it.

## Compile target

Start with freestanding GNU C for x86_64, one logical CPU, one modern
split RX/TX pair, a dedicated interrupt, fixed MAC and MTU 1500. Disable
merged buffers, packed queues, hardware offloads, multiqueue, aggregation,
XDP, AF_XDP, suspend and migration for the first traffic gate. Do not
assume a feature bit eliminates references in the translation unit.

The source hashes recorded by the design are
`9d7f704852de64d324b3583de3c639762895dfb4a00ef788a7109ac6591e340b` for
the release archive and
`d570fafbef3e21b1c9a3d9ff8c133957495c05fc084628ede2e0ba09144e55c7` for
the driver. Authenticate the release separately before use. Record the
exact config, compiler, flags, generated inputs, licences and every linked
object. The design identifies this driver as GPL-2.0-or-later. Audit
each later driver independently, including v2-only combinations. Keep
native GPL-3.0 objects and OS model headers out of the link.

## Estimated compatibility work

The ranges are engineer-weeks for one developer familiar with the
exchange. They include independent declarations, implementations and
focused tests. The left column estimates work to compile and account
for the link. The right column is **additional** work for correct
behavior through probe, traffic, removal and fault injection.

| Group | Types and constants to represent | Functions, macros and callbacks to account for | Compile | Run |
| --- | --- | --- | ---: | ---: |
| Build and compiler | fixed-width and endian types, `size_t`, `gfp_t`, `bool`, `__iomem`, `__percpu`, `__rcu`, errno, config and module annotations | `IS_ENABLED`, `BIT`, `GENMASK`, `ARRAY_SIZE`, `container_of`, `ALIGN`, `min_t`, `max_t`, `BUILD_BUG_ON`, `WARN_ON_ONCE`, `ERR_PTR`, `PTR_ERR`, `IS_ERR`, module parameters, driver registration and table macros, string and formatting helpers | 1–2 | 1 |
| Core, CPU and synchronization | `list_head`, `hlist_node`, `atomic_t`, `refcount_t`, `spinlock_t`, `mutex`, `completion`, `rcu_head`, `cpumask_t`, hotplug states | list traversal, bit operations, `READ_ONCE`, `WRITE_ONCE`, memory barriers, spin lock and IRQ-save pairs, `mutex_lock`, `mutex_unlock`, `rcu_read_lock`, `rcu_dereference`, `call_rcu`, `synchronize_rcu`, `alloc_percpu`, `this_cpu_ptr`, `for_each_online_cpu`, `cpuhp_setup_state_multi`, instance add/remove and unwind | 1–2 | 3–5 |
| Time and deferred work | `work_struct`, `delayed_work`, `workqueue_struct`, `timer_list`, `ktime_t`, jiffies and tick rate | `INIT_WORK`, `INIT_DELAYED_WORK`, `schedule_work`, `schedule_delayed_work`, `mod_delayed_work`, `cancel_work_sync`, `cancel_delayed_work_sync`, `flush_work`, timer setup/modification/deletion, `msecs_to_jiffies`, time comparisons, sleep and wake | 0.5–1 | 2–3 |
| Allocation, fragments and DMA | `page`, `page_frag_cache`, `page_pool`, `scatterlist`, `dma_addr_t`, DMA directions, GFP flags | `kmalloc`, `kzalloc`, `kcalloc`, `kfree`, page allocation and references, `page_address`, `virt_to_page`, `page_frag_alloc`, `page_frag_free`, `sg_init_table`, `sg_set_buf`, `sg_set_page`, `sg_dma_address`, `sg_dma_len`, DMA map/error/sync/unmap pairs, coherent allocation and free | 1–2 | 3–5 |
| Device, Virtio and configuration | `device`, `device_driver`, `virtio_device`, `virtio_driver`, `virtio_device_id`, `virtio_config_ops`, `virtio_net_config`, feature masks, status, endian and config types | `register_virtio_driver`, unregister, match/validate/probe/remove/config_changed callbacks, `virtio_has_feature`, `virtio_cread`, `virtio_cread_bytes`, `virtio_cwrite`, `virtio_device_ready`, `virtio_reset_device`, device logging and private data access | 1–2 | 2–4 |
| Queues and transport | `virtqueue`, `virtqueue_info`, split descriptors and rings, callback and affinity masks, `irqreturn_t`, queue contexts | `virtio_find_vqs`, queue deletion, `virtqueue_add_inbuf`, `virtqueue_add_inbuf_ctx`, premapped variants, `virtqueue_add_outbuf`, `virtqueue_add_sgs`, `virtqueue_get_buf`, `virtqueue_get_buf_ctx`, `virtqueue_detach_unused_buf`, `virtqueue_kick_prepare`, `virtqueue_notify`, `virtqueue_kick`, callback disable/enable/prepare/delayed, `virtqueue_poll`, ring size, broken state, affinity, IRQ registration and synchronization | 1–2 | 3–5 |
| Ethernet device lifecycle | `net_device`, `net_device_ops`, `netdev_queue`, `netdev_features_t`, `netdev_tx_t`, `rtnl_link_stats64`, `sockaddr`, `ethhdr`, `vlan_ethhdr` | `alloc_etherdev_mq`, `netdev_priv`, `register_netdev`, `unregister_netdev`, `free_netdev`, RTNL lock pairs, `ndo_open`, `ndo_stop`, `ndo_start_xmit`, set MAC/MTU/features, `eth_hw_addr_set`, address validation, carrier, attach/detach, real queue counts, stop/wake subqueue, TX lock and credit accounting | 1–2 | 2–4 |
| Packet lifetime | `sk_buff`, `skb_shared_info`, `skb_frag_t`, `virtio_net_hdr`, merged and hash header forms, checksum and GSO flags | `alloc_skb`, `napi_alloc_skb`, `build_skb`, `skb_reserve`, `skb_put`, `skb_push`, `skb_pull`, `skb_headroom`, `skb_add_rx_frag`, `skb_copy_bits`, `skb_to_sgvec`, `skb_linearize`, queue mapping, header conversion, checksum, `eth_type_trans`, `consume_skb`, `napi_consume_skb`, `dev_kfree_skb_any`, `netdev_xmit_more` | 1–2 | 3–5 |
| NAPI and delivery | `napi_struct`, poll callbacks, GRO result, softirq state, poll weight and budget | `netif_napi_add`, `netif_napi_add_tx`, `netif_napi_del`, `napi_enable`, `napi_disable`, `napi_schedule_prep`, `__napi_schedule`, `napi_schedule_irqoff`, `napi_complete_done`, `napi_gro_receive`, reschedule, RX refill, TX completion wake | 0.5–1 | 2–3 |
| Control and statistics | `virtio_net_ctrl_hdr`, MAC/VLAN/RSS controls, `ethtool_ops`, ring/channel/coalescing and link settings, `u64_stats_sync`, per-queue counters | control command completion, VLAN and RX mode callbacks, `ethtool_op_get_link`, statistics and strings, `u64_stats_update_begin`, `u64_stats_update_end`, retrying readers, config work and carrier notifications | 1–2 | 1–3 |
| Disabled paths still parsed | `bpf_prog`, `xdp_buff`, `xdp_frame`, `xdp_rxq_info`, `xsk_buff_pool`, `netdev_bpf`, `netlink_ext_ack`, RSS keys, PM callbacks | XDP registration, buffer conversion, redirect and flush, BPF program references, XSK allocation/DMA/completion, queue resize/reset, suspend/restore, configuration-specific error helpers | 1–3 | 1–2 |

Budget **10–21 engineer-weeks** for the compile and link inventory,
then **23–40** more for this restricted working runtime. These are
planning ranges, not measured symbol counts. The latter estimate
includes refusal and unwind for excluded facilities. Full offloads,
XDP, multi-queue, SMP, a second driver and physical qualification are
outside it. Allow another **4–8** weeks across the kernel and OS for
the original domain, image, grant and proxy work. Re-estimate the
remaining loader, allocation and external package work against the
current fixture before using this historical allowance.

## Exit checks in the separate repository

1. Compile the exact external translation unit against the independent
   header tree. Capture header dependencies, preprocessor configuration,
   layout probes, relocations, undefined symbols, driver callbacks and
   final link map. Classify every requirement as local implementation,
   checked exchange adapter, compile-only declaration with a demonstrated
   unreachable path, or blocker. Reject surprise helpers and native
   imports. Never return success from a missing operation.
2. Keep Linux synchronization, logical IRQ depth, work, timers and RCU
   inside the domain. Test atomic sleep refusal, interrupted spin owners,
   cancel during self-requeue, delayed queue destruction and suspended
   readers. Prove negative probe paths, including CPU notification failure
   after device readiness. Publish only after registration, open and
   carrier checks. Reverse every partial acquisition.
3. Adapt the driver to the bounded network queue grants. Preserve the
   complete Ethernet frame including the saved MAC header. Copy before
   releasing the last fragment or DMA reference. Test zero RX budget,
   exact-budget repoll, notification recheck and refill under pressure.
4. Account for each native TX token through busy retry, consumption,
   local drop, descriptor submission, reclaim or cancellation. Cap
   native credit at eight and size the internal ring for its wake
   threshold. Prove active TX NAPI with working affinity or an independent
   reclaim path. Test a final short batch followed by peer silence.
5. Keep proxy calls bounded under native network gates. Preserve a live
   loopback stream across external loss. Rebuild the external generation,
   recheck MAC and routes, and demonstrate bounded shutdown before native
   scheduling and IRQ admission close. Use an external peer with packet
   accounting, byte digests and an interrupt-suppression negative control.

Public interface references include the [Virtio API](https://docs.kernel.org/6.18/driver-api/virtio/virtio.html),
[network driver APIs](https://docs.kernel.org/6.18/networking/kapi.html),
[NAPI](https://docs.kernel.org/6.18/networking/napi.html) and
[DMA API](https://docs.kernel.org/6.18/core-api/dma-api.html).
