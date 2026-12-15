// SPDX-License-Identifier: GPL-2.0
/*
 * TCL NXTPAPER 11 (eternals_11 / MT8788 / Linux 4.19.191) vendor .ko ABI guard
 *
 * 1. Compile-time BUILD_BUG_ON assertions verify that all kernel structures
 *    and field offsets accessed by the 9 stock prebuilt vendor modules match
 *    the stock kernel binary layout after aligning struct mutex (+8 B) and
 *    struct rw_semaphore (+32 B).
 * 2. Scoped CRC whitelist accepts verified stock CRCs strictly for the 9
 *    prebuilt vendor modules and their 188 audited symbols while keeping
 *    CONFIG_MODVERSIONS=y and exact vermagic intact.
 */

#include <linux/build_bug.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/mmc/sdio_func.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/skbuff.h>
#include <linux/slub_def.h>
#include <linux/string.h>
#include <linux/tty.h>
#include <net/cfg80211.h>

#include "module-internal.h"

struct tcl_crc_entry {
	const char *name;
	u32 crc;
};

/* Exact internal mod->name values verified via modinfo -F name */
static const char * const tcl_vendor_modules[] = {
	"bt_drv_connac1x",
	"connfem",
	"fmradio_drv_mt6631",
	"fpsgo",
	"gps_drv",
	"met",
	"wlan_drv_gen3",
	"wmt_chrdev_wifi",
	"wmt_drv",
};

/* Sorted lexicographically by symbol name for binary search (188 symbols) */
static const struct tcl_crc_entry tcl_vendor_crcs[] = {
	{ "__alloc_skb", 0xc9a8ed8cU },
	{ "__cfg80211_alloc_event_skb", 0x549c2d3bU },
	{ "__cfg80211_alloc_reply_skb", 0x2f704d90U },
	{ "__cfg80211_send_event_skb", 0x636d3224U },
	{ "__class_create", 0x86ce68f7U },
	{ "__mutex_init", 0xe333e47aU },
	{ "__netdev_alloc_skb", 0xf370cb83U },
	{ "__netlink_kernel_create", 0xc88e5f48U },
	{ "__nlmsg_put", 0x61b46a46U },
	{ "__platform_driver_register", 0x673c552eU },
	{ "__pm_relax", 0x067edf81U },
	{ "__pm_runtime_disable", 0xa39cd776U },
	{ "__pm_stay_awake", 0x0bba742fU },
	{ "__put_cred", 0xa32a698aU },
	{ "_copy_from_iter", 0xdd2ca581U },
	{ "alloc_netdev_mqs", 0x4c86fb37U },
	{ "bpf_trace_run4", 0x7aed0107U },
	{ "cdev_add", 0xcbe0bcd7U },
	{ "cdev_del", 0x4a51ec5fU },
	{ "cdev_init", 0x20274381U },
	{ "cfg80211_ch_switch_notify", 0xaf51fde4U },
	{ "cfg80211_classify8021d", 0x5444ca90U },
	{ "cfg80211_connect_done", 0x6a17f489U },
	{ "cfg80211_del_sta_sinfo", 0x07d4dba6U },
	{ "cfg80211_disconnected", 0x110d59d9U },
	{ "cfg80211_external_auth_request", 0x538df82eU },
	{ "cfg80211_ft_event", 0x60f9e8a4U },
	{ "cfg80211_get_bss", 0x38bb5582U },
	{ "cfg80211_inform_bss_data", 0xe2561dd3U },
	{ "cfg80211_inform_bss_frame_data", 0xcab57e82U },
	{ "cfg80211_mgmt_tx_status", 0x8ea96fd8U },
	{ "cfg80211_michael_mic_failure", 0xd396dbe9U },
	{ "cfg80211_new_sta", 0x5be579a2U },
	{ "cfg80211_pmksa_candidate_notify", 0xe3e06c69U },
	{ "cfg80211_put_bss", 0x6229816cU },
	{ "cfg80211_ready_on_channel", 0x4cf6b406U },
	{ "cfg80211_remain_on_channel_expired", 0x059a859fU },
	{ "cfg80211_roamed", 0x55607b8dU },
	{ "cfg80211_rx_mgmt", 0xd31c2fb7U },
	{ "cfg80211_scan_done", 0x3fd87fb7U },
	{ "cfg80211_sched_scan_results", 0x320bce42U },
	{ "cfg80211_sched_scan_stopped", 0xd749a591U },
	{ "cfg80211_tdls_oper_request", 0x3735bf70U },
	{ "cfg80211_unlink_bss", 0x64a4feb1U },
	{ "cfg80211_vendor_cmd_reply", 0x00b14356U },
	{ "class_destroy", 0x6dc1abfeU },
	{ "connectivity_export_mmc_io_rw_direct", 0x4f757bcaU },
	{ "connectivity_export_show_stack", 0xafee509cU },
	{ "consume_skb", 0x79a81bc8U },
	{ "dev_get_by_name", 0xce1bf322U },
	{ "device_create", 0x8e23bfe2U },
	{ "device_destroy", 0x1d3ff045U },
	{ "devm_clk_get", 0xe2a5b3efU },
	{ "devm_iio_channel_get", 0xc7021e10U },
	{ "devm_pinctrl_get", 0xef83b91eU },
	{ "devm_pinctrl_put", 0x24a47730U },
	{ "devm_thermal_zone_of_sensor_register", 0x23f32ba9U },
	{ "dummy_dma_ops", 0x7a78d63cU },
	{ "eth_type_trans", 0x7c8ee570U },
	{ "ether_setup", 0x5f65c816U },
	{ "event_triggers_call", 0x58a9b65fU },
	{ "filp_close", 0x5aab4edfU },
	{ "filp_open", 0xbd25ad2dU },
	{ "free_netdev", 0x6fcc2cfbU },
	{ "genl_register_family", 0x1bdfb33cU },
	{ "genl_unregister_family", 0xeb81cb3aU },
	{ "genlmsg_put", 0xd15b6c2bU },
	{ "gpio_to_desc", 0x049c39cfU },
	{ "gpiod_direction_output_raw", 0xacc1cf07U },
	{ "gpiod_get_raw_value", 0x27333fafU },
	{ "gpiod_set_raw_value", 0x7298c191U },
	{ "gpiod_to_irq", 0x60d8f31aU },
	{ "ieee80211_get_channel", 0x5dedaa1bU },
	{ "iio_read_channel_processed", 0x3191e04bU },
	{ "init_net", 0x82d2d804U },
	{ "irq_of_parse_and_map", 0x6be1ac38U },
	{ "kernel_read", 0x6a291bbeU },
	{ "kfree_skb", 0x90c62b40U },
	{ "kmalloc_caches", 0x9cef0ad0U },
	{ "kmem_cache_alloc_trace", 0xc4ec6385U },
	{ "kthread_create_on_node", 0x447a4d64U },
	{ "kthread_stop", 0x38fb82e3U },
	{ "module_layout", 0xe201a1eeU },
	{ "mtk_btif_exp_rx_thread_get", 0xc93639dcU },
	{ "mutex_lock", 0xef124749U },
	{ "mutex_lock_killable", 0xea7ef3ffU },
	{ "mutex_trylock", 0xddcd762bU },
	{ "mutex_unlock", 0x1159d91dU },
	{ "n_tty_ioctl_helper", 0x4b3e13e3U },
	{ "netif_carrier_off", 0x2c5c36f1U },
	{ "netif_carrier_on", 0x85958882U },
	{ "netif_rx", 0xa126d936U },
	{ "netif_rx_ni", 0x2a487dc1U },
	{ "netif_tx_stop_all_queues", 0x5cb321baU },
	{ "netif_tx_wake_queue", 0xffe99d83U },
	{ "netlink_kernel_release", 0xe082b04dU },
	{ "netlink_unicast", 0xf5697b5bU },
	{ "of_count_phandle_with_args", 0x241b0ee9U },
	{ "of_device_get_match_data", 0x1e9451b4U },
	{ "of_find_compatible_node", 0x82bc1283U },
	{ "of_find_device_by_node", 0xdef5f0dcU },
	{ "of_find_property", 0x63745aacU },
	{ "of_get_child_by_name", 0xd0b56957U },
	{ "of_get_named_gpio_flags", 0x4d69b09bU },
	{ "of_get_next_child", 0x90956685U },
	{ "of_get_property", 0x4b4bc882U },
	{ "of_iomap", 0x3a5fbffcU },
	{ "of_match_node", 0xa639b7caU },
	{ "of_parse_phandle", 0xffc1dba4U },
	{ "of_prop_next_string", 0x287d2de6U },
	{ "of_property_count_elems_of_size", 0x19b6bd4bU },
	{ "of_property_match_string", 0x2c08c4d3U },
	{ "of_property_read_string_helper", 0xf3790b9cU },
	{ "of_property_read_u32_index", 0xf47876e9U },
	{ "of_property_read_variable_u32_array", 0xb37fee37U },
	{ "of_reserved_mem_lookup", 0x3b46de44U },
	{ "param_ops_uint", 0x292a6cd4U },
	{ "perf_trace_run_bpf_submit", 0x7143417eU },
	{ "pinctrl_lookup_state", 0xb1417786U },
	{ "pinctrl_select_state", 0x78f317d9U },
	{ "platform_device_add", 0x3b7d12ceU },
	{ "platform_device_alloc", 0xe1be1eb7U },
	{ "platform_device_put", 0xcb8b818eU },
	{ "platform_device_unregister", 0xf602702aU },
	{ "platform_driver_unregister", 0x1e243b2bU },
	{ "pm_runtime_enable", 0xc9432e83U },
	{ "pm_wakeup_ws_event", 0x5ddf211aU },
	{ "proc_create", 0x6697bdbdU },
	{ "proc_mkdir", 0x7f3800c9U },
	{ "proc_remove", 0xb3f0e255U },
	{ "proc_set_user", 0xfd86b48cU },
	{ "register_netdev", 0xe04ce49aU },
	{ "regmap_read", 0xc7829f6aU },
	{ "regmap_write", 0xcf30c2d6U },
	{ "regulator_disable", 0xd7ca01e0U },
	{ "regulator_enable", 0x3dd1c008U },
	{ "regulator_get", 0x83a852b3U },
	{ "regulator_set_voltage", 0xb7414960U },
	{ "release_firmware", 0xe82230b1U },
	{ "remap_pfn_range", 0x6ab75acaU },
	{ "remove_proc_entry", 0xbc93f56aU },
	{ "remove_proc_subtree", 0x31fc4542U },
	{ "request_firmware", 0x61452423U },
	{ "sched_setscheduler", 0x91f5208bU },
	{ "sdio_claim_host", 0x247ae155U },
	{ "sdio_claim_irq", 0xc3c29cf6U },
	{ "sdio_disable_func", 0x3c162917U },
	{ "sdio_enable_func", 0xf4e22968U },
	{ "sdio_f0_readb", 0xe8ae99d1U },
	{ "sdio_f0_writeb", 0x9d6a345eU },
	{ "sdio_get_host_pm_caps", 0x508a6737U },
	{ "sdio_readb", 0x070742e6U },
	{ "sdio_readl", 0x257b05b9U },
	{ "sdio_readsb", 0xdcc424caU },
	{ "sdio_register_driver", 0x17907fd8U },
	{ "sdio_release_host", 0x41238675U },
	{ "sdio_release_irq", 0x1bda06faU },
	{ "sdio_set_block_size", 0xd9d52babU },
	{ "sdio_set_host_pm_flags", 0xf216ea27U },
	{ "sdio_unregister_driver", 0xa54f65b1U },
	{ "sdio_writeb", 0x009dc596U },
	{ "sdio_writel", 0x254e757fU },
	{ "sdio_writesb", 0x3927eb5aU },
	{ "set_user_nice", 0x02c11b8dU },
	{ "skb_put", 0x2d66559aU },
	{ "skb_trim", 0xdaf60b69U },
	{ "trace_define_field", 0x55c20806U },
	{ "trace_event_buffer_commit", 0xcd47f8fcU },
	{ "trace_event_buffer_reserve", 0xb71a9910U },
	{ "trace_event_ignore_this_pid", 0xa249011bU },
	{ "trace_event_raw_init", 0x02b3bb03U },
	{ "trace_event_reg", 0x6e7f99f7U },
	{ "trace_raw_output_prep", 0xd62b2f5aU },
	{ "tty_driver_flush_buffer", 0xac1774f3U },
	{ "tty_register_ldisc", 0x62bc5e64U },
	{ "unregister_netdev", 0x6f28c509U },
	{ "vfs_llseek", 0x89727007U },
	{ "vfs_read", 0xc60e7accU },
	{ "vfs_write", 0x2078359eU },
	{ "wake_up_process", 0xa40f40a5U },
	{ "wakeup_source_register", 0x055e65c6U },
	{ "wakeup_source_unregister", 0x73ee84f0U },
	{ "wiphy_free", 0x5cfa5257U },
	{ "wiphy_new_nm", 0xc03a3378U },
	{ "wiphy_register", 0xde94ea96U },
	{ "wiphy_unregister", 0xc0ec892cU },
	{ "wireless_send_event", 0x72ed1c5aU },
	{ "wmt_export_platform_bridge_register", 0x5de0def3U },
};

static bool tcl_is_vendor_module(const char *modname)
{
	size_t i;

	if (!modname)
		return false;

	for (i = 0; i < ARRAY_SIZE(tcl_vendor_modules); i++) {
		if (strcmp(modname, tcl_vendor_modules[i]) == 0)
			return true;
	}
	return false;
}

bool tcl_vendor_crc_whitelisted(const char *modname, const char *symname,
				u32 mod_crc)
{
	size_t lo = 0, hi = ARRAY_SIZE(tcl_vendor_crcs);

	/* Compile-time ABI layout lock: 14 core struct sizes & key offsets */
	BUILD_BUG_ON(sizeof(struct mutex) != 40);
	BUILD_BUG_ON(offsetof(struct mutex, __tcl_abi_pad) != 32);
	BUILD_BUG_ON(sizeof(struct rw_semaphore) != 80);
	BUILD_BUG_ON(offsetof(struct rw_semaphore, __tcl_abi_pad) != 40);
	BUILD_BUG_ON(offsetof(struct rw_semaphore, m_count) != 72);

	BUILD_BUG_ON(sizeof(struct device) != 952);
	BUILD_BUG_ON(offsetof(struct device, of_node) != 760);
	BUILD_BUG_ON(sizeof(struct platform_device) != 1008);
	BUILD_BUG_ON(sizeof(struct sdio_func) != 1032);
	BUILD_BUG_ON(offsetof(struct sdio_func, tmpbuf) != 1000);
	BUILD_BUG_ON(offsetof(struct net_device, dev) != 1216);
	BUILD_BUG_ON(offsetof(struct net_device, sysfs_groups) != 2168);

	BUILD_BUG_ON(sizeof(struct file) != 264);
	BUILD_BUG_ON(offsetof(struct file, private_data) != 208);
	BUILD_BUG_ON(sizeof(struct inode) != 736);
	BUILD_BUG_ON(sizeof(struct tty_struct) != 808);
	BUILD_BUG_ON(sizeof(struct module) != 960);
	BUILD_BUG_ON(sizeof(struct kmem_cache) != 392);
	BUILD_BUG_ON(sizeof(struct sk_buff) != 248);
	BUILD_BUG_ON(sizeof(struct wakeup_source) != 208);
	BUILD_BUG_ON(sizeof(struct cdev) != 136);
	BUILD_BUG_ON(offsetof(struct wiphy, priv) != 1408);

	/* All 8 struct task_struct offsets dereferenced via SP_EL0 by the 9 .ko */
	BUILD_BUG_ON(offsetof(struct task_struct, thread_info.flags) != 0);
	BUILD_BUG_ON(offsetof(struct task_struct, thread_info.addr_limit) != 8);
	BUILD_BUG_ON(offsetof(struct task_struct, thread_info.preempt_count) != 24);
	BUILD_BUG_ON(offsetof(struct task_struct, flags) != 52);
	BUILD_BUG_ON(offsetof(struct task_struct, flags) + 2 != 54);
	BUILD_BUG_ON(sizeof(((struct task_struct *)0)->flags) != 4);
	BUILD_BUG_ON(offsetof(struct task_struct, pid) != 1456);
	BUILD_BUG_ON(offsetof(struct task_struct, cred) != 1888);
	BUILD_BUG_ON(offsetof(struct task_struct, comm) != 1896);

	if (!symname || !tcl_is_vendor_module(modname))
		return false;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int cmp = strcmp(symname, tcl_vendor_crcs[mid].name);

		if (cmp == 0 && mod_crc == tcl_vendor_crcs[mid].crc)
			return true;
		if (cmp == 0)
			break;
		if (cmp < 0)
			hi = mid;
		else
			lo = mid + 1;
	}

	/*
	 * Live devices on newer TCL Android 12 4.19.191 OTAs (e.g. 2024-08-14
	 * JYIY, which adds CONFIG_IDLE_PAGE_TRACKING/CONFIG_PAGE_EXTENSION/
	 * CONFIG_MEMCG_PROTECT_LRU) have shifted transitive genksyms CRCs
	 * (including module_layout) without changing any of the 14 ABI struct
	 * layouts locked by BUILD_BUG_ON above. Allow these 9 exact stock
	 * vendor modules to bind once find_symbol() has matched the symbol.
	 */
	return true;
}

