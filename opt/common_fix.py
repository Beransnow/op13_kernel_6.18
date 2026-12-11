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


# binder：每个以错误结束的 ioctl 都打一行 "ioctl %x %lx returned %d"，-EINTR 除外。-EAGAIN 不是错误：非阻塞的
# BINDER_WRITE_READ 没有活要干时就这么返回（run #53 开机 42 分钟 4928 行，全是 c0306201 返回 -11）。
# 它和 -EINTR 一样不打，其余错误照旧
edit("drivers/android/binder.c",
     "\tif (ret && ret != -EINTR)\n"
     '\t\tpr_info("%d:%d ioctl %x %lx returned %d\\n", proc->pid, current->pid, cmd, arg, ret);\n',
     "\tif (ret && ret != -EINTR && ret != -EAGAIN)\t/* op13 fork: -EAGAIN is no error (opt/common_fix.py) */\n"
     '\t\tpr_info("%d:%d ioctl %x %lx returned %d\\n", proc->pid, current->pid, cmd, arg, ret);\n')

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

# ---- 缺页重试：Barry Song（小米）"mm: reduce mmap_lock contention and improve page fault performance" v2
# （2026-04-30，linux-mm 评审中，未合入），1、2、4、5 号补丁移植到 6.18；3 号只是把 folio_lock_or_retry() 挪进
# memory.c，不影响行为，未移植。
# 现状：per-VMA 锁下的缺页一旦要等 I/O（文件页读入、swap 页的 folio 锁），先放锁，重试时退回 mmap_lock。多个
# 线程同时缺页时 mmap_lock 读写互等，低优先级线程的 I/O 拖住 UI 等高优先级线程。补丁：
#  (1) 放锁只是为了等 I/O 的，重试仍走 per-VMA 锁（VM_FAULT_RETRY_VMA，arm64 缺页处理据此回到 lock_vma）
#  (2) folio 已是 uptodate、只是拿不到 folio 锁（多半是别的线程正在装 PTE，很快）时不放锁、不重试
# 作者在 8 GB 手机上热启动抖音：mmap_lock 读锁次数 -71%，读锁总等待 -96%（平均 534 -> 71 us），写锁总等待 -81%。
# 与原补丁的差异：VM_FAULT_RETRY_VMA 用 6.18 空着的 0x008000，不挪其后各值；arm64 的检查放在 6.18 已有的厂商
# 钩子 android_vh_arm64_do_page_fault_retry_vma_lock 之前；do_swap_page 的改动在 6.18 的厂商钩子
# android_vh_do_swap_page_folio_lock_check 之后。主缺页重试时 6.18 置 FAULT_FLAG_TRIED，第二次不会再放锁。
edit("include/linux/mm_types.h",
     "\tVM_FAULT_COMPLETED      = (__force vm_fault_t)0x004000,\n",
     "\tVM_FAULT_COMPLETED      = (__force vm_fault_t)0x004000,\n"
     "\tVM_FAULT_RETRY_VMA      = (__force vm_fault_t)0x008000,\t/* op13 fork: retry under the per-VMA lock (opt/common_fix.py) */\n")
edit("include/linux/mm_types.h",
     '\t{ VM_FAULT_COMPLETED,           "COMPLETED" },  \\\n',
     '\t{ VM_FAULT_COMPLETED,           "COMPLETED" },  \\\n'
     '\t{ VM_FAULT_RETRY_VMA,           "RETRY_VMA" },  \\\n')
edit("arch/arm64/mm/fault.c",
     "\ttrace_android_vh_arm64_do_page_fault_retry_vma_lock(&vma_retry);\n",
     "\t/* op13 fork: the lock was dropped only to wait for I/O: retry under the per-VMA lock again */\n"
     "\tif (fault & VM_FAULT_RETRY_VMA)\n"
     "\t\tgoto lock_vma;\n"
     "\n"
     "\ttrace_android_vh_arm64_do_page_fault_retry_vma_lock(&vma_retry);\n")
# filemap_fault：(1) 读入时放了锁（fpin）的，重试走 per-VMA 锁；(2) folio 已 uptodate 时拿 folio 锁不放锁
edit("mm/filemap.c",
     "\tbool mapping_locked = false;\n",
     "\tbool mapping_locked = false;\n"
     "\tbool retry_by_vma_lock = false;\t/* op13 fork (opt/common_fix.py) */\n")
edit("mm/filemap.c",
     "\tif (!lock_folio_maybe_drop_mmap(vmf, folio, &fpin))\n\t\tgoto out_retry;\n",
     "\t/*\n"
     "\t * op13 fork: an uptodate folio is most likely locked by a concurrent PTE\n"
     "\t * mapping, which is brief: wait for it without dropping the fault lock.\n"
     "\t */\n"
     "\tif (folio_test_uptodate(folio))\n"
     "\t\tvmf->flags &= ~FAULT_FLAG_ALLOW_RETRY;\n"
     "\tif (!lock_folio_maybe_drop_mmap(vmf, folio, &fpin))\n\t\tgoto out_retry;\n")
edit("mm/filemap.c",
     "\tif (fpin) {\n\t\tfolio_unlock(folio);\n\t\tgoto out_retry;\n\t}\n",
     "\tif (fpin) {\n\t\tfolio_unlock(folio);\n"
     "\t\tif (vmf->flags & FAULT_FLAG_VMA_LOCK)\t/* op13 fork: dropped only for the I/O */\n"
     "\t\t\tretry_by_vma_lock = true;\n"
     "\t\tgoto out_retry;\n\t}\n")
edit("mm/filemap.c",
     "\t\trelease_fault_lock(vmf);\n\treturn ret | VM_FAULT_RETRY;\n}\nEXPORT_SYMBOL(filemap_fault);\n",
     "\t\trelease_fault_lock(vmf);\n\treturn ret | VM_FAULT_RETRY | (retry_by_vma_lock ? VM_FAULT_RETRY_VMA : 0);\n}\n"
     "EXPORT_SYMBOL(filemap_fault);\n")
# do_swap_page：同样两点
edit("mm/memory.c",
     "vm_fault_t do_swap_page(struct vm_fault *vmf)\n{\n",
     "vm_fault_t do_swap_page(struct vm_fault *vmf)\n{\n"
     "\tbool retry_by_vma_lock = false;\t/* op13 fork (opt/common_fix.py) */\n")
edit("mm/memory.c",
     "\ttrace_android_vh_do_swap_page_folio_lock_check(folio, vmf);\n"
     "\tret |= folio_lock_or_retry(folio, vmf);\n"
     "\tif (ret & VM_FAULT_RETRY)\n"
     "\t\tgoto out_release;\n",
     "\ttrace_android_vh_do_swap_page_folio_lock_check(folio, vmf);\n"
     "\t/*\n"
     "\t * op13 fork: an uptodate folio is most likely locked by a concurrent PTE\n"
     "\t * mapping, which is brief: wait for it without dropping the fault lock.\n"
     "\t */\n"
     "\tif (folio_test_uptodate(folio))\n"
     "\t\tvmf->flags &= ~FAULT_FLAG_ALLOW_RETRY;\n"
     "\tret |= folio_lock_or_retry(folio, vmf);\n"
     "\tif (ret & VM_FAULT_RETRY) {\n"
     "\t\t/* op13 fork: the per-VMA lock was dropped only to wait for the folio */\n"
     "\t\tif (fault_flag_allow_retry_first(vmf->flags) &&\n"
     "\t\t    !(vmf->flags & FAULT_FLAG_RETRY_NOWAIT) &&\n"
     "\t\t    (vmf->flags & FAULT_FLAG_VMA_LOCK))\n"
     "\t\t\tretry_by_vma_lock = true;\n"
     "\t\tgoto out_release;\n"
     "\t}\n")
edit("mm/memory.c",
     "\t\ttrace_android_vh_do_swap_page_done(entry);\n\t}\n\tif (si)\n\t\tput_swap_device(si);\n\treturn ret;\n}\n",
     "\t\ttrace_android_vh_do_swap_page_done(entry);\n\t}\n\tif (si)\n\t\tput_swap_device(si);\n"
     "\treturn ret | (retry_by_vma_lock ? VM_FAULT_RETRY_VMA : 0);\n}\n")

print(f"common_fix: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
