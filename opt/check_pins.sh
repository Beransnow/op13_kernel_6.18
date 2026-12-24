#!/usr/bin/env bash
# 核对已有源码目录与 scripts/fetch.sh 锁定 SHA，不符则原地增量更新（src/common 由 workflow 单独处理）
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

update_inplace() {
	local kind=$1 path=$2 url=$3 rev=$4 mirror=$5
	git -C "$path" checkout -- . 2>/dev/null || true
	git -C "$path" clean -fdq 2>/dev/null || true
	if git -C "$path" remote get-url origin >/dev/null 2>&1; then
		git -C "$path" remote set-url origin "$url"
	else
		git -C "$path" remote add origin "$url"
	fi
	if git -C "$path" cat-file -e "$rev^{commit}" 2>/dev/null; then
		git -C "$path" -c advice.detachedHead=false checkout -q "$rev" || return 1
		[ "$(git -C "$path" rev-parse -q --verify HEAD 2>/dev/null)" = "$rev" ]
		return $?
	fi
	local args=(-q --depth 1 --no-tags)
	[ "$kind" = sparse ] && args+=(--filter=blob:none)
	local neg=()
	if git -C "$path" rev-parse -q --verify HEAD >/dev/null 2>&1; then
		neg=(--negotiation-tip=HEAD)
	fi
	_fetch_one() {
		local remote=$1 tmo=$2 rc=0
		if [ -n "$tmo" ]; then
			timeout "$tmo" git -C "$path" fetch "${args[@]}" "${neg[@]}" "$remote" "$rev" || rc=$?
			[ "$rc" = 0 ] && return 0
			[ "$rc" = 124 ] && return 124
			[ ${#neg[@]} -gt 0 ] || return "$rc"
			timeout "$tmo" git -C "$path" fetch "${args[@]}" "$remote" "$rev"
		else
			git -C "$path" fetch "${args[@]}" "${neg[@]}" "$remote" "$rev" && return 0
			[ ${#neg[@]} -gt 0 ] || return 1
			git -C "$path" fetch "${args[@]}" "$remote" "$rev"
		fi
	}
	if [ -z "$mirror" ]; then
		_fetch_one origin "" || return 1
	else
		_fetch_one origin 90 || _fetch_one "$mirror" "" || return 1
	fi
	git -C "$path" -c advice.detachedHead=false checkout -q FETCH_HEAD || return 1
	[ "$(git -C "$path" rev-parse -q --verify HEAD 2>/dev/null)" = "$rev" ]
}

ref8550_changed=0
while IFS='|' read -r kind path url rev mirror; do
	[ "$path" = src/common ] && continue
	if [ ! -d "$path/.git" ]; then
		[ "$path" = ref_8550 ] && ref8550_changed=1
		echo "check_pins: $path: absent (fetch.sh fetches it)"
		continue
	fi
	cur=$(git -C "$path" rev-parse -q --verify HEAD 2>/dev/null || true)
	soc_integrated=0
	# src/soc 顶层为 6.18 集成提交，基线在 HEAD~1
	if [ "$cur" != "$rev" ] && [ "$path" = src/soc ] \
		&& [ "$(git -C "$path" log -1 --format=%s 2>/dev/null)" = "Apply reference 6.18 SoC integration" ]; then
		cur=$(git -C "$path" rev-parse -q --verify 'HEAD~1' 2>/dev/null || true)
		soc_integrated=1
	fi
	if [ "$cur" = "$rev" ]; then
		echo "check_pins: $path: ${rev:0:12} ok"
		continue
	fi
	[ "$path" = ref_8550 ] && ref8550_changed=1
	if [ "$soc_integrated" = 1 ]; then
		git -C "$path" reset --hard -q HEAD~1 || true
	fi
	if update_inplace "$kind" "$path" "$url" "$rev" "$mirror"; then
		echo "check_pins: $path: ${cur:0:12} -> ${rev:0:12} (incremental)"
	else
		echo "::warning::check_pins: $path 增量更新失败（${cur:0:12} -> ${rev:0:12}）：删除，由 fetch.sh 重新拉取"
		rm -rf "$path"
	fi
done < <(python3 -I - scripts/fetch.sh <<'PY'
import re, sys
t = open(sys.argv[1], encoding="utf-8").read()
rows = []
for m in re.finditer(r'^\s*"([^"|]+)\|([^"|]+)\|([0-9a-f]{40})(?:\|([^"]*))?"', t, re.M):
    rows.append(("input", m.group(1), m.group(2), m.group(3), m.group(4) or ""))
for m in re.finditer(r'^fetch_sparse (\S+) (\S+) \\\n\s*([0-9a-f]{40})', t, re.M):
    rows.append(("sparse", m.group(1), m.group(2), m.group(3), ""))
if len(rows) < 7:
    sys.exit("check_pins: only %d pins parsed from scripts/fetch.sh" % len(rows))
for r in rows:
    print("|".join(r))
PY
)

# nomount 需完整历史计算版本号
if [ "$(git -C src/nomount rev-parse --is-shallow-repository 2>/dev/null || true)" = true ]; then
	echo "::warning::check_pins: src/nomount 是浅克隆（版本号会算成 1）：删除，由 fetch.sh 带完整历史重新拉取"
	rm -rf src/nomount
fi
# ref_8550 变更时本地回退 src/soc 集成提交，由 fetch.sh 零流量重新打补丁
if [ "$ref8550_changed" = 1 ] && [ -d src/soc/.git ]; then
	if [ "$(git -C src/soc log -1 --format=%s 2>/dev/null)" = "Apply reference 6.18 SoC integration" ]; then
		if git -C src/soc reset --hard -q HEAD~1 && git -C src/soc clean -fdq; then
			echo "check_pins: ref_8550 已更新：src/soc 本地回退至基线，由 fetch.sh 重新集成（零重拉）"
		else
			echo "::warning::check_pins: src/soc 本地回退失败：删除，由 fetch.sh 重新拉取"
			rm -rf src/soc
		fi
	fi
fi
