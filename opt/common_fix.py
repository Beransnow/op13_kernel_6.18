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

print(f"common_fix: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
