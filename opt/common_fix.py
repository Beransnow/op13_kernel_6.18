#!/usr/bin/env python3
"""opt/common_fix.py <src/common> —— fork 自己对 GKI 内核源码的小修改（tools/prep_common.sh 调用；幂等）。

每条锚点必须正好一处，否则中止。src/common 每次构建前都还原成干净的工作树，所以每次都重新打。
"""
import os
import sys

C = os.path.abspath(sys.argv[1])
changed = []


def edit(rel, old, new, done=None):
    """old -> new in rel, once; skipped when `done` (default: new) is already there"""
    p = os.path.join(C, rel)
    with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
        t = f.read()
    if (done or new) in t:
        return
    if t.count(old) != 1:
        sys.exit(f"common_fix: {rel}: anchor found {t.count(old)} times: {old.strip()[:70]!r}")
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(t.replace(old, new, 1))
    changed.append(rel)


# arm64：Android 默认 rodata=full，线性映射（整个物理内存在内核里的映射）只能用 4 KB 页，内核访问页缓存、slab、
# 网络缓冲区时 TLB 压力大。6.18 在 CPU 支持 BBML2、且不会产生 TLB 冲突异常时，线性映射改用大块映射，需要改权限时
# 再就地拆分。名单只收厂商担保过不产生冲突异常的实现，Oryon 不在其中。一加 13 的 8 颗 Oryon 核（MIDR 0x514f0014、
# 0x513f0014）都报告 ID_AA64MMFR2_EL1.BBM = 2（run #53 上的只读探测模块）。Qualcomm 没有担保"无冲突异常"：
# 加入名单是 fork 的实验。开机加载约 600 个模块时会大量拆分线性映射，冲突异常若存在，开机阶段就会暴露
edit("arch/arm64/kernel/cpufeature.c",
     "\t\tMIDR_ALL_VERSIONS(MIDR_AMPERE1A),\n\t\t{}\n\t};\n\n\t/* Does our cpu guarantee to never raise TLB conflict aborts? */\n",
     "\t\tMIDR_ALL_VERSIONS(MIDR_AMPERE1A),\n"
     "\t\tMIDR_ALL_VERSIONS(MIDR_QCOM_ORYON_X1),\t/* op13 fork: BBM=2 on all cores, no abort attestation (opt/common_fix.py) */\n"
     "\t\t{}\n\t};\n\n\t/* Does our cpu guarantee to never raise TLB conflict aborts? */\n")

# 缺页重试（Barry Song v2 的 1、2、4、5）已进上游：tools/perf_tune.py 的 fault_retry()（上游 53b58f4，
# OP13_PERF=1 时施加），这里不再重复

# memcomp / zsmalloc / 6.18 内存热路径 -O3：上游 tools/perf_tune.py 的 -O3 名单里没有这些文件。名单的标记不在
# （OP13_PERF=0）就跳过，不报错；memcomp.c 只在 memcomp 打开时存在
_MK = "mm/Makefile"
_MK_MARK = "# op13 fork: memcomp/zsmalloc -O3 (opt/common_fix.py)"
_mk_path = os.path.join(C, _MK)
with open(_mk_path, encoding="utf-8", errors="surrogateescape", newline="") as f:
    _mk = f.read()
if "# op13 perf: -O3 (tools/perf_tune.py)" in _mk and _MK_MARK not in _mk:
    if not _mk.endswith("\n"):
        _mk += "\n"
    _objs = ["zsmalloc"]
    if os.path.exists(os.path.join(C, "mm/memcomp.c")):
        _objs.append("memcomp")
    # 6.18 缺页/映射热路径：vma、mmap 在缺页与 mmap 主路径上，huge_memory 在 THP 上，madvise 在
    # MADV_* 与 khugepaged 协作路径上
    _objs += ["vma", "mmap", "huge_memory", "madvise"]
    _mk += "\n" + _MK_MARK + "\n" + "".join(
        f"CFLAGS_{o}.o += -O3 -mno-global-merge\n" for o in _objs)
    with open(_mk_path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(_mk)
    changed.append(_MK)

# contpte.o：arch/arm64/mm/Makefile，上游 -O3 名单只收了 fault.o。pte 连续映射的拆分/合并是 fork 的
# 大块映射路径上最热的一段，标记不在时同样静默跳过
_MK_A64 = "arch/arm64/mm/Makefile"
_MK_A64_MARK = "# op13 fork: contpte -O3 (opt/common_fix.py)"
_a64_path = os.path.join(C, _MK_A64)
with open(_a64_path, encoding="utf-8", errors="surrogateescape", newline="") as f:
    _a64 = f.read()
if "# op13 perf: -O3 (tools/perf_tune.py)" in _a64 and _MK_A64_MARK not in _a64:
    if not _a64.endswith("\n"):
        _a64 += "\n"
    _a64 += "\n" + _MK_A64_MARK + "\n" + "CFLAGS_contpte.o += -O3 -mno-global-merge\n"
    with open(_a64_path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(_a64)
    changed.append(_MK_A64)

# SLUB per-CPU sheaves：6.18 只给 mm/vma_init.c（vma）与 lib/maple_tree.c（maple_node）开了容量 32，其余走
# 普通 freelist。dentry / filp / skbuff_head_cache 是全系统分配量最大的几个 cache（run #63 上 dentry 15.3 万
# 活跃对象），批量搬移能少走 slab freelist。sheaf 的 cache 不参与合并，slub_debug 打开时内核自动忽略该参数
edit("fs/file_table.c",
     "\t\t.freeptr_offset = offsetof(struct file, f_freeptr),\n"
     "\t};\n"
     "\n"
     '\tfilp_cachep = kmem_cache_create("filp", sizeof(struct file), &args,\n'
     "\t\t\t\tSLAB_HWCACHE_ALIGN | SLAB_PANIC |\n"
     "\t\t\t\tSLAB_ACCOUNT | SLAB_TYPESAFE_BY_RCU);\n"
     "\n"
     "\targs.freeptr_offset = offsetof(struct backing_file, bf_freeptr);\n",
     "\t\t.freeptr_offset = offsetof(struct file, f_freeptr),\n"
     "\t\t.sheaf_capacity = 32,\t/* op13 fork: sheaves for filp (opt/common_fix.py) */\n"
     "\t};\n"
     "\n"
     '\tfilp_cachep = kmem_cache_create("filp", sizeof(struct file), &args,\n'
     "\t\t\t\tSLAB_HWCACHE_ALIGN | SLAB_PANIC |\n"
     "\t\t\t\tSLAB_ACCOUNT | SLAB_TYPESAFE_BY_RCU);\n"
     "\n"
     "\targs.freeptr_offset = offsetof(struct backing_file, bf_freeptr);\n"
     "\targs.sheaf_capacity = 0;\t/* op13 fork: bfilp stays default (opt/common_fix.py) */\n")

edit("fs/dcache.c",
     "\tdentry_cache = KMEM_CACHE_USERCOPY(dentry,\n"
     "\t\tSLAB_RECLAIM_ACCOUNT|SLAB_PANIC|SLAB_ACCOUNT,\n"
     "\t\td_shortname.string);\n",
     "\t/* op13 fork: sheaves for dentry (opt/common_fix.py) */\n"
     "\tstruct kmem_cache_args args = {\n"
     "\t\t.align = __alignof__(struct dentry),\n"
     "\t\t.useroffset = offsetof(struct dentry, d_shortname.string),\n"
     "\t\t.usersize = sizeof_field(struct dentry, d_shortname.string),\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\n"
     '\tdentry_cache = kmem_cache_create("dentry", sizeof(struct dentry), &args,\n'
     "\t\tSLAB_RECLAIM_ACCOUNT|SLAB_PANIC|SLAB_ACCOUNT);\n")

edit("net/core/skbuff.c",
     '\tnet_hotdata.skbuff_cache = kmem_cache_create_usercopy("skbuff_head_cache",\n'
     "\t\t\t\t\t      sizeof(struct sk_buff),\n"
     "\t\t\t\t\t      0,\n"
     "\t\t\t\t\t      SLAB_HWCACHE_ALIGN|SLAB_PANIC|\n"
     "\t\t\t\t\t\tFLAG_SKB_NO_MERGE,\n"
     "\t\t\t\t\t      offsetof(struct sk_buff, cb),\n"
     "\t\t\t\t\t      sizeof_field(struct sk_buff, cb),\n"
     "\t\t\t\t\t      NULL);\n",
     "\t/* op13 fork: sheaves for skbuff_head_cache (opt/common_fix.py) */\n"
     "\tstruct kmem_cache_args args = {\n"
     "\t\t.useroffset = offsetof(struct sk_buff, cb),\n"
     "\t\t.usersize = sizeof_field(struct sk_buff, cb),\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\n"
     '\tnet_hotdata.skbuff_cache = kmem_cache_create("skbuff_head_cache",\n'
     "\t\t\t\t\t      sizeof(struct sk_buff),\n"
     "\t\t\t\t\t      &args,\n"
     "\t\t\t\t\t      SLAB_HWCACHE_ALIGN|SLAB_PANIC|\n"
     "\t\t\t\t\t\tFLAG_SKB_NO_MERGE);\n")

# anon_vma / anon_vma_chain：每个进程的每个 VMA 都挂一条 anon_vma_chain，进程 fork/exit 与 rmap 遍历是
# 高频分配点（run #63 上 anon_vma_chain 活跃对象数仅次于 dentry）。两者都开 sheaf；slab_common.c 的
# find_mergeable() 对 sheaf_capacity 非 0 的 cache 直接返回 NULL（不参与合并），slub.c 也有专门的
# rcu_free sheaf 批量 call_rcu 路径，SLAB_TYPESAFE_BY_RCU 与 ctor 都不是障碍
edit("mm/rmap.c",
     "\tanon_vma_cachep = kmem_cache_create(\"anon_vma\", sizeof(struct anon_vma),\n"
     "\t\t\t0, SLAB_TYPESAFE_BY_RCU|SLAB_PANIC|SLAB_ACCOUNT,\n"
     "\t\t\tanon_vma_ctor);\n"
     "\tanon_vma_chain_cachep = KMEM_CACHE(anon_vma_chain,\n"
     "\t\t\tSLAB_PANIC|SLAB_ACCOUNT);\n",
     "\t/* op13 fork: sheaves for anon_vma / anon_vma_chain (opt/common_fix.py) */\n"
     "\tstruct kmem_cache_args anon_vma_args = {\n"
     "\t\t.ctor = anon_vma_ctor,\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\tstruct kmem_cache_args anon_vma_chain_args = {\n"
     "\t\t.align = __alignof__(struct anon_vma_chain),\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\n"
     "\tanon_vma_cachep = kmem_cache_create(\"anon_vma\", sizeof(struct anon_vma),\n"
     "\t\t\t&anon_vma_args, SLAB_TYPESAFE_BY_RCU|SLAB_PANIC|SLAB_ACCOUNT);\n"
     "\tanon_vma_chain_cachep = kmem_cache_create(\"anon_vma_chain\",\n"
     "\t\t\tsizeof(struct anon_vma_chain), &anon_vma_chain_args,\n"
     "\t\t\tSLAB_PANIC|SLAB_ACCOUNT);\n")

edit("mm/zsmalloc.c",
     "static int create_cache(struct zs_pool *pool)\n"
     "{\n"
     "\tchar *name;\n"
     "\n"
     "\tname = kasprintf(GFP_KERNEL, \"zs_handle-%s\", pool->name);\n"
     "\tif (!name)\n"
     "\t\treturn -ENOMEM;\n"
     "\tpool->handle_cachep = kmem_cache_create(name, ZS_HANDLE_SIZE,\n"
     "\t\t\t\t\t\t0, 0, NULL);\n",
     "static int create_cache(struct zs_pool *pool)\n"
     "{\n"
     "\tstruct kmem_cache_args zs_handle_args = {\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\tchar *name;\n"
     "\n"
     "\tname = kasprintf(GFP_KERNEL, \"zs_handle-%s\", pool->name);\n"
     "\tif (!name)\n"
     "\t\treturn -ENOMEM;\n"
     "\tpool->handle_cachep = kmem_cache_create(name, ZS_HANDLE_SIZE,\n"
     "\t\t\t\t\t\t&zs_handle_args, 0);\n")

edit("security/security.c",
     "\t/*\n"
     "\t * Create any kmem_caches needed for blobs\n"
     "\t */\n"
     "\tif (blob_sizes.lbs_file)\n"
     "\t\tlsm_file_cache = kmem_cache_create(\"lsm_file_cache\",\n"
     "\t\t\t\t\t\t   blob_sizes.lbs_file, 0,\n"
     "\t\t\t\t\t\t   SLAB_PANIC, NULL);\n",
     "\t/*\n"
     "\t * Create any kmem_caches needed for blobs\n"
     "\t */\n"
     "\tif (blob_sizes.lbs_file) {\n"
     "\t\tstruct kmem_cache_args lsm_file_args = {\n"
     "\t\t\t.sheaf_capacity = 32,\n"
     "\t\t};\n"
     "\n"
     "\t\tlsm_file_cache = kmem_cache_create(\"lsm_file_cache\",\n"
     "\t\t\t\t\t\t   blob_sizes.lbs_file,\n"
     "\t\t\t\t\t\t   &lsm_file_args,\n"
     "\t\t\t\t\t\t   SLAB_PANIC);\n"
     "\t}\n")

edit("mm/vmalloc.c",
     "void __init vmalloc_init(void)\n"
     "{\n"
     "\tstruct shrinker *vmap_node_shrinker;\n"
     "\tstruct vmap_area *va;\n"
     "\tstruct vmap_node *vn;\n"
     "\tstruct vm_struct *tmp;\n"
     "\tint i;\n"
     "\n"
     "\t/*\n"
     "\t * Create the cache for vmap_area objects.\n"
     "\t */\n"
     "\tvmap_area_cachep = KMEM_CACHE(vmap_area, SLAB_PANIC);\n",
     "void __init vmalloc_init(void)\n"
     "{\n"
     "\tstruct shrinker *vmap_node_shrinker;\n"
     "\tstruct vmap_area *va;\n"
     "\tstruct vmap_node *vn;\n"
     "\tstruct vm_struct *tmp;\n"
     "\tint i;\n"
     "\tstruct kmem_cache_args vmap_area_args = {\n"
     "\t\t.align = __alignof__(struct vmap_area),\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\n"
     "\t/*\n"
     "\t * Create the cache for vmap_area objects.\n"
     "\t */\n"
     "\tvmap_area_cachep = kmem_cache_create(\"vmap_area\",\n"
     "\t\t\t\t\t     sizeof(struct vmap_area),\n"
     "\t\t\t\t\t     &vmap_area_args, SLAB_PANIC);\n")

edit("kernel/pid.c",
     "void __init pid_idr_init(void)\n"
     "{\n"
     "\t/* Verify no one has done anything silly: */\n"
     "\tBUILD_BUG_ON(PID_MAX_LIMIT >= PIDNS_ADDING);\n"
     "\n"
     "\t/* bump default and minimum pid_max based on number of cpus */\n"
     "\tinit_pid_ns.pid_max = min(pid_max_max, max_t(int, init_pid_ns.pid_max,\n"
     "\t\t\t\t  PIDS_PER_CPU_DEFAULT * num_possible_cpus()));\n"
     "\tpid_max_min = max_t(int, pid_max_min,\n"
     "\t\t\t\tPIDS_PER_CPU_MIN * num_possible_cpus());\n"
     "\tpr_info(\"pid_max: default: %u minimum: %u\\n\", init_pid_ns.pid_max, pid_max_min);\n"
     "\n"
     "\tidr_init(&init_pid_ns.idr);\n"
     "\n"
     "\tinit_pid_ns.pid_cachep = kmem_cache_create(\"pid\",\n"
     "\t\t\tstruct_size_t(struct pid, numbers, 1),\n"
     "\t\t\t__alignof__(struct pid),\n"
     "\t\t\tSLAB_HWCACHE_ALIGN | SLAB_PANIC | SLAB_ACCOUNT,\n"
     "\t\t\tNULL);\n",
     "void __init pid_idr_init(void)\n"
     "{\n"
     "\tstruct kmem_cache_args pid_args = {\n"
     "\t\t.align = __alignof__(struct pid),\n"
     "\t\t.sheaf_capacity = 32,\n"
     "\t};\n"
     "\n"
     "\t/* Verify no one has done anything silly: */\n"
     "\tBUILD_BUG_ON(PID_MAX_LIMIT >= PIDNS_ADDING);\n"
     "\n"
     "\t/* bump default and minimum pid_max based on number of cpus */\n"
     "\tinit_pid_ns.pid_max = min(pid_max_max, max_t(int, init_pid_ns.pid_max,\n"
     "\t\t\t\t  PIDS_PER_CPU_DEFAULT * num_possible_cpus()));\n"
     "\tpid_max_min = max_t(int, pid_max_min,\n"
     "\t\t\t\tPIDS_PER_CPU_MIN * num_possible_cpus());\n"
     "\tpr_info(\"pid_max: default: %u minimum: %u\\n\", init_pid_ns.pid_max, pid_max_min);\n"
     "\n"
     "\tidr_init(&init_pid_ns.idr);\n"
     "\n"
     "\tinit_pid_ns.pid_cachep = kmem_cache_create(\"pid\",\n"
     "\t\t\tstruct_size_t(struct pid, numbers, 1),\n"
     "\t\t\t&pid_args,\n"
     "\t\t\tSLAB_HWCACHE_ALIGN | SLAB_PANIC | SLAB_ACCOUNT);\n")

edit("lib/radix-tree.c",
     "\tint ret;\n"
     "\n"
     "\tBUILD_BUG_ON(RADIX_TREE_MAX_TAGS + __GFP_BITS_SHIFT > 32);\n"
     "\tBUILD_BUG_ON(ROOT_IS_IDR & ~GFP_ZONEMASK);\n"
     "\tBUILD_BUG_ON(XA_CHUNK_SIZE > 255);\n"
     "\tradix_tree_node_cachep = kmem_cache_create(\"radix_tree_node\",\n"
     "\t\t\tsizeof(struct radix_tree_node), 0,\n"
     "\t\t\tSLAB_PANIC | SLAB_RECLAIM_ACCOUNT,\n"
     "\t\t\tradix_tree_node_ctor);\n",
     "\tint ret;\n"
     "\tstruct kmem_cache_args radix_tree_node_args = {\n"
     "\t\t.ctor = radix_tree_node_ctor,\n"
     "\t\t.sheaf_capacity = 16,\n"
     "\t};\n"
     "\n"
     "\tBUILD_BUG_ON(RADIX_TREE_MAX_TAGS + __GFP_BITS_SHIFT > 32);\n"
     "\tBUILD_BUG_ON(ROOT_IS_IDR & ~GFP_ZONEMASK);\n"
     "\tBUILD_BUG_ON(XA_CHUNK_SIZE > 255);\n"
     "\tradix_tree_node_cachep = kmem_cache_create(\"radix_tree_node\",\n"
     "\t\t\tsizeof(struct radix_tree_node),\n"
     "\t\t\t&radix_tree_node_args,\n"
     "\t\t\tSLAB_PANIC | SLAB_RECLAIM_ACCOUNT);\n")

# bootloader/vendor_boot 在 CONFIG_CMDLINE_EXTEND 尾部追加了两条“背刺”参数，
# 会覆盖内核/CONFIG_CMDLINE 的设置，只能在这里中和：
# 1) nohugevmalloc：高通/一加 vendor_boot 传入后把 vmap_allow_huge 关掉，
#    导致 >=2MB 的 vmalloc/kvzalloc（如 f2fs_build_segment_manager 52 MB、
#    bpf_map_area_alloc 8 MB 等，真机共 88 条 / 805 MB）退回 4K 页、推高 dTLB miss。
#    本 fork 已启用 Oryon BBML2 与 vmalloc/vmap v12 CONT_PTE，忽略 bootloader 的 nohugevmalloc。
edit("mm/vmalloc.c",
     "static int __init set_nohugevmalloc(char *str)\n"
     "{\n"
     "\tvmap_allow_huge = false;\n"
     "\treturn 0;\n"
     "}\n"
     "early_param(\"nohugevmalloc\", set_nohugevmalloc);\n",
     "static int __init set_nohugevmalloc(char *str)\n"
     "{\n"
     "\t/* op13 fork: ignore bootloader nohugevmalloc (opt/common_fix.py) */\n"
     "\tpr_info(\"vmalloc: ignoring bootloader nohugevmalloc (vmap_allow_huge=%d)\\n\", vmap_allow_huge);\n"
     "\treturn 0;\n"
     "}\n"
     "early_param(\"nohugevmalloc\", set_nohugevmalloc);\n")

# 2) stack_depot_disable=off：gki_defconfig 的 CONFIG_CMDLINE 前段已经传了
#    stack_depot_disable=on，但一加 bootloader 在尾部拼了 stack_depot_disable=off 把它翻回去，
#    开机白白 via memblock 划走 16 MB 连续线性内存（order: 12 哈希表）和 8192 个池槽位。
#    改为只允许设为禁用（=on），忽略后续 bootloader 传来的 =off。
edit("lib/stackdepot.c",
     "static int __init disable_stack_depot(char *str)\n"
     "{\n"
     "\treturn kstrtobool(str, &stack_depot_disabled);\n"
     "}\n"
     "early_param(\"stack_depot_disable\", disable_stack_depot);\n",
     "static int __init disable_stack_depot(char *str)\n"
     "{\n"
     "\t/* op13 fork: keep stack_depot_disable=on; ignore later bootloader =off (opt/common_fix.py) */\n"
     "\tbool val;\n"
     "\tint ret = kstrtobool(str, &val);\n"
     "\n"
     "\tif (!ret && val)\n"
     "\t\tstack_depot_disabled = true;\n"
     "\treturn ret;\n"
     "}\n"
     "early_param(\"stack_depot_disable\", disable_stack_depot);\n")

# TEXT_HOT 起始对齐到 2MB PMD 块（SZ_2M），消除 TEXT_HOT 与 TEXT_UNLIKELY 共享 2MB 块，
# 使二者收敛至 2 个 2MB 块，仅增约 128 KiB padding。
edit("include/asm-generic/vmlinux.lds.h",
     "\t\tTEXT_UNLIKELY\t\t\t\t\t\t\\\n"
     "\t\t. = ALIGN(PAGE_SIZE);\t\t\t\t\t\\\n"
     "\t\tTEXT_HOT\t\t\t\t\t\t\\\n",
     "\t\tTEXT_UNLIKELY\t\t\t\t\t\t\\\n"
     "\t\t. = ALIGN(SZ_2M);\t/* op13 fork: 2MB PMD align (opt/common_fix.py) */\t\\\n"
     "\t\tTEXT_HOT\t\t\t\t\t\t\\\n")

# CS-PGO: binder_debug() is a real out-of-line varargs function and the hot
# binder_ioctl/binder_transaction paths called it ~140M times.  Move the mask
# test to the call sites and keep the varargs body in a noinline slow path.
edit("drivers/android/binder.c",
     "static __printf(2, 3) void binder_debug(int mask, const char *format, ...)\n"
     "{\n"
     "\tstruct va_format vaf;\n"
     "\tva_list args;\n"
     "\n"
     "\tif (binder_debug_mask & mask) {\n"
     "\t\tva_start(args, format);\n"
     "\t\tvaf.va = &args;\n"
     "\t\tvaf.fmt = format;\n"
     "\t\tpr_info_ratelimited(\"%pV\", &vaf);\n"
     "\t\tva_end(args);\n"
     "\t}\n"
     "}\n",
     "static noinline __printf(2, 3) void __binder_debug(int mask, const char *format, ...)\n"
     "{\n"
     "\tstruct va_format vaf;\n"
     "\tva_list args;\n"
     "\n"
     "\tif (binder_debug_mask & mask) {\n"
     "\t\tva_start(args, format);\n"
     "\t\tvaf.va = &args;\n"
     "\t\tvaf.fmt = format;\n"
     "\t\tpr_info_ratelimited(\"%pV\", &vaf);\n"
     "\t\tva_end(args);\n"
     "\t}\n"
     "}\n"
     "\n"
     "/* op13 fork: short-circuit the out-of-line varargs call at the call sites (opt/common_fix.py) */\n"
     "#define binder_debug(mask, x...) \\\n"
     "\tdo { \\\n"
     "\t\tif (unlikely(binder_debug_mask & (mask))) \\\n"
     "\t\t\t__binder_debug(mask, x); \\\n"
     "\t} while (0)\n")

# Same shape for binder_alloc_debug: it is already a macro; just add the
# unlikely branch hint around the runtime debug_mask test.
edit("drivers/android/binder_alloc.c",
     "#define binder_alloc_debug(mask, x...) \\\n"
     "\tdo { \\\n"
     "\t\tif (binder_alloc_debug_mask & mask) \\\n"
     "\t\t\tpr_info_ratelimited(x); \\\n"
     "\t} while (0)\n",
     "#define binder_alloc_debug(mask, x...) \\\n"
     "\tdo { \\\n"
     "\t\tif (unlikely(binder_alloc_debug_mask & (mask))) \\\n"
     "\t\t\tpr_info_ratelimited(x); \\\n"
     "\t} while (0)\n")

print(f"common_fix: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
