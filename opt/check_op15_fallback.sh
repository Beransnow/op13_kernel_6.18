#!/usr/bin/env bash
# opt/check_op15_fallback.sh [summary.txt] —— 找出 pass 1 里 OnePlus 13 自己的版本编译失败、随后被
# build_vendor.sh 的 pass 2 静默换成 OnePlus 15（6.12 树）版本的模块。
#
# 这种回退不会让构建失败，但 op15 模块可能与 op13 的用户态（rmnet_shs 的 /proc/shs 布局）或
# op13 的其他模块（MODVERSIONS=n，结构体布局差异加载时不报错）不兼容。下面 ACCEPTED 里的模块
# 已逐个对比过源码：op15 版就是 op13 版的 6.12 移植，保留；其余任何回退都按错误处理。
# 输出写到 stdout，在 GitHub Actions 里同时写 step summary 和 ::error:: 注解。
set -euo pipefail
SUMMARY=${1:-out/vendor-log/summary.txt}
ACCEPTED="oplus_bsp_dfr_kmsg_wb oplus_bsp_dfr_last_boot_reason oplus_bsp_kswapd_opt oplus_bsp_proactive_compact"

[ -f "$SUMMARY" ] || { echo "check_op15_fallback: 没有 $SUMMARY（build_vendor.sh 未运行）" >&2; exit 1; }
split=$(grep -n '^build_vendor: pass 1 built' "$SUMMARY" | head -1 | cut -d: -f1 || true)
if [ -z "$split" ]; then
    echo "check_op15_fallback: $SUMMARY 中没有 pass 1 结束行，无法判断" >&2
    exit 1
fi
# pass 1 失败过的模块（Bazel 模块 "FAILED (op13, ..."，Makefile 目录模块 "FAILED (vendor/..."）
failed1=$(head -n "$split" "$SUMMARY" | sed -nE 's/^build_vendor: ([^ :]+): FAILED .*/\1/p' | sort -u)
# pass 1 之后最终由 op15 树编出的模块
built15=$(tail -n +"$split" "$SUMMARY" | sed -nE 's/^build_vendor: ([^ :]+): built \(op15.*/\1/p' | sort -u)
# 之后又在 op13 树里重试成功的不算回退
built13_late=$(tail -n +"$split" "$SUMMARY" | grep -E '^build_vendor: [^ :]+: built \(' | grep -v ': built (op15' \
    | sed -nE 's/^build_vendor: ([^ :]+): built .*/\1/p' | sort -u)

fallback=$(comm -12 <(echo "$failed1") <(echo "$built15") | comm -23 - <(echo "$built13_late") || true)
bad=
report="### op13 → op15 回退检查"$'\n'
if [ -z "$fallback" ]; then
    report+="没有模块从 op13 回退到 op15。"$'\n'
else
    report+="| 模块 | 结论 |"$'\n'"|---|---|"$'\n'
    for m in $fallback; do
        if [[ " $ACCEPTED " == *" $m "* ]]; then
            report+="| $m | 已核对，op15 版即 op13 版的 6.12 移植 |"$'\n'
        else
            report+="| $m | **未核对的回退** |"$'\n'
            bad="$bad $m"
        fi
    done
fi
printf '%s' "$report" | tee -a "${GITHUB_STEP_SUMMARY:-/dev/null}"
for m in $bad; do
    echo "::error::$m: op13 版在 pass 1 失败，被静默换成了 op15 版（见 out/vendor-log/op13-$m.log 或对应 mk 日志）"
done
[ -z "$bad" ]
