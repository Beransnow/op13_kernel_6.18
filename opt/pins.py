#!/usr/bin/env python3
"""按 opt/pins.conf 解析外部源码最新提交并临时改写 scripts/fetch.sh。"""
import atexit
import fnmatch
import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.request

args = sys.argv[1:]
mode = "follow"
if args[:1] == ["--mode"]:
    mode, args = args[1], args[2:]
if mode not in ("follow", "upstream") or len(args) != 1:
    sys.exit(__doc__)
root = os.path.abspath(args[0])
fetch_sh = os.path.join(root, "scripts", "fetch.sh")
warnings, _prov_cache = [], {}
SHA40 = re.compile(r"[0-9a-f]{40}")


def git(*a, timeout=90):
    return subprocess.run(["git", *a], capture_output=True, text=True, timeout=timeout,
                          env={**os.environ, "GIT_TERMINAL_PROMPT": "0"})


def ls_remote(url, *patterns):
    for _ in range(2):
        try:
            r = git("ls-remote", url, *patterns, timeout=45)
        except subprocess.TimeoutExpired:
            continue
        if r.returncode == 0:
            refs = {}
            for line in r.stdout.splitlines():
                sha, ref = line.split("\t")
                if ref.endswith("^{}"):
                    refs[ref[:-3]] = sha
                else:
                    refs.setdefault(ref, sha)
            return refs
    return {}


def googlesource_branch_tip(url, branch):
    try:
        with urllib.request.urlopen(f"{url.rstrip('/')}/+log/refs/heads/{branch}?format=JSON&n=1", timeout=15) as r:
            body = r.read().decode("utf-8", "replace")
        if body.startswith(")]}'"):
            body = body.split("\n", 1)[1] if "\n" in body else ""
        cand = json.loads(body)["log"][0]["commit"]
        return cand if SHA40.fullmatch(cand) else None
    except Exception:
        return None


def vkey(s):
    return [int(x) if x.isdigit() else x for x in re.split(r"(\d+)", s)]


def resolve_branch(url, branch):
    ref = "refs/heads/" + branch
    sha = ls_remote(url, ref).get(ref)
    if not sha and re.match(r"https://[^/]+\.googlesource\.com(?:/|$)", url):
        sha = googlesource_branch_tip(url, branch)
    return sha, branch


def resolve_tag(url, pattern):
    pats = ["refs/tags/" + pattern] + ([] if pattern.endswith("*") else ["refs/tags/" + pattern + "^{}"])
    refs = ls_remote(url, *pats)
    tags = [r[10:] for r in refs if fnmatch.fnmatch(r[10:], pattern)]
    if not tags:
        return None, None
    best = max(tags, key=vkey)
    return refs["refs/tags/" + best], best


def _provenance_text(url, sha, path):
    key = (url, sha, path)
    if key in _prov_cache:
        return _prov_cache[key]
    local_ref = os.path.join(root, "ref_8550")
    if os.path.isdir(os.path.join(local_ref, ".git")):
        r = git("-C", local_ref, "show", f"{sha}:{path}", timeout=15)
        if r.returncode == 0:
            _prov_cache[key] = r.stdout
            return r.stdout
    m = re.fullmatch(r"https://github\.com/([^/]+/[^/]+?)(?:\.git)?/?", url)
    if m:
        try:
            with urllib.request.urlopen(f"https://raw.githubusercontent.com/{m.group(1)}/{sha}/{path}", timeout=15) as resp:
                _prov_cache[key] = resp.read().decode("utf-8")
                return _prov_cache[key]
        except Exception:
            pass
    repo_key = ("_repo", url, sha)
    d = _prov_cache.get(repo_key)
    if not d:
        tmp = tempfile.TemporaryDirectory()
        d = tmp.name
        if any(git("-C", d, *a, timeout=180).returncode for a in (
            ("init", "-q"), ("remote", "add", "origin", url),
            ("fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", sha),
        )):
            tmp.cleanup()
            return None
        _prov_cache[repo_key] = d
        atexit.register(tmp.cleanup)
    r = git("-C", d, "show", f"{sha}:{path}", timeout=180)
    if r.returncode:
        return None
    _prov_cache[key] = r.stdout
    return r.stdout


def provenance(url, sha, path, key):
    txt = _provenance_text(url, sha, path)
    if not txt:
        return None
    data = json.loads(txt)
    if isinstance(data, dict) and key in data:
        return data[key]
    for e in (data if isinstance(data, list) else data.get("repositories", [])):
        if key in (e.get("component"), e.get("name")):
            return e.get("revision")
    return None


# Parse pinned inputs from scripts/fetch.sh
text = open(fetch_sh, encoding="utf-8").read()
pins = {m.group(2): {"url": m.group(3), "sha": m.group(4), "kind": "input"}
        for m in re.finditer(r'^(\s*")([^"|]+)\|([^"|]+)\|([0-9a-f]{40})((?:\|[^"]*)?")', text, re.M)}
if m := re.search(r'^fetch_sparse (\S+) (\S+) \\\n\s*([0-9a-f]{40})', text, re.M):
    pins[m.group(1)] = {"url": m.group(2), "sha": m.group(3), "kind": "sparse"}
for m in re.finditer(r'^([A-Z0-9]+)_URL=(\S+)\n\1_REV=([0-9a-f]{40})', text, re.M):
    if path := {"KSU": "src/KernelSU-LKM", "NOMOUNT": "src/nomount"}.get(m.group(1)):
        pins[path] = {"url": m.group(2), "sha": m.group(3), "kind": "var", "var": m.group(1)}
if len(pins) < 8:
    sys.exit(f"pins: only {len(pins)} pins parsed from scripts/fetch.sh")

# Resolve pins.conf
rows, used, watches = [], {}, []
for ln in open(os.path.join(root, "opt", "pins.conf"), encoding="utf-8"):
    f = ln.split("#", 1)[0].split()
    if not f:
        continue
    name, how, rest = f[0], f[1], f[2:]
    if how == "watch":
        if mode != "upstream":
            watches.append((name, rest[0], rest[1], rest[2], resolve_branch(rest[0], rest[1])[0]))
        continue
    if name not in pins:
        warnings.append(f"{name}: not pinned in scripts/fetch.sh, skipped")
        continue
    p = pins[name]
    sha = label = None
    if mode == "upstream" or how == "upstream":
        sha, label = p["sha"], "upstream"
    elif how == "branch":
        sha, label = resolve_branch(p["url"], rest[0])
    elif how == "tag":
        sha, label = resolve_tag(p["url"], rest[0])
    elif how == "ref8550":
        if ref := used.get("ref_8550"):
            sha = provenance(pins["ref_8550"]["url"], ref, rest[0], rest[1])
            label = f"ref_8550 {rest[0].rsplit('/', 1)[-1]}"
    else:
        sys.exit(f"pins: {name}: unknown way {how}")

    if not sha or not SHA40.fullmatch(sha):
        local_sha = None
        if mode == "follow" and os.path.exists(os.path.join(root, name, ".git")):
            try:
                r = git("-C", os.path.join(root, name), "rev-parse", "HEAD", timeout=15)
                cand = r.stdout.strip()
                if r.returncode == 0 and SHA40.fullmatch(cand):
                    local_sha = cand
            except (subprocess.TimeoutExpired, OSError):
                pass
        if local_sha:
            sha, label = local_sha, "local HEAD (unresolved)"
            warnings.append(f"{name}: could not resolve {how} {' '.join(rest)}: "
                            f"keeping local HEAD {local_sha[:12]} instead of downgrading to old upstream pin {p['sha'][:12]}")
        else:
            warnings.append(f"{name}: could not resolve {how} {' '.join(rest)}: upstream pin kept")
            sha, label = p["sha"], "upstream (unresolved)"
    used[name] = sha
    rows.append((name, f"{how} {' '.join(rest)}", label, p["sha"], sha))

# Rewrite scripts/fetch.sh
new = text
for name, _, _, old, sha in rows:
    if sha == old:
        continue
    p = pins[name]
    if p["kind"] == "input":
        new, n = re.subn(r'(")' + re.escape(name) + r'\|([^"|]+)\|' + old, lambda m: f'{m.group(1)}{name}|{m.group(2)}|{sha}', new)
    elif p["kind"] == "sparse":
        new, n = re.subn(r'(fetch_sparse ' + re.escape(name) + r' \S+ \\\n\s*)' + old, lambda m: m.group(1) + sha, new)
    elif p["kind"] == "var":
        new, n = re.subn(rf'^({p["var"]}_REV=){old}$', lambda m: m.group(1) + sha, new, flags=re.M)
    else:
        sys.exit(f"pins: {name}: unknown kind {p['kind']}")
    if n != 1:
        sys.exit(f"pins: {name}: rewrite matched {n} times")
if new != text:
    open(fetch_sh, "w", encoding="utf-8").write(new)

# Write src/pins.lock + console & GitHub summary
os.makedirs(os.path.join(root, "src"), exist_ok=True)
with open(os.path.join(root, "src", "pins.lock"), "w", encoding="utf-8") as f:
    f.write("# path\tway\tresolved as\tupstream pin\tused\n")
    for r in rows:
        f.write("\t".join(r) + "\n")

moved = sum(1 for r in rows if r[4] != r[3])
print(f"pins: mode {mode}: {len(rows)} sources, {moved} past upstream's pin")
for name, way, label, old, sha in rows:
    print(f"  {name:20} {way:44} {old[:12]} -> {sha[:12]}" + ("" if sha == old else f"  ({label})"))
for name, url, branch, known, tip in watches:
    state = "unreachable" if not tip else ("up to date" if tip.startswith(known) else f"moved to {tip[:12]}: port again")
    print(f"  watch {name:14} {branch:28} ported {known[:12]}: {state}")
for w in warnings:
    print(f"::warning::pins: {w}")

if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
    with open(summary, "a", encoding="utf-8") as f:
        f.write(f"### 外部源码（opt/pins.conf，pins={mode}）\n\n| 源码 | 方式 | 上游锁定 | 本次使用 |\n|:--|:--|:--|:--|\n")
        for name, way, label, old, sha in rows:
            f.write(f"| {name} | {way} | `{old[:12]}` | `{sha[:12]}`{'' if sha == old else ' ⬆ ' + label} |\n")
        if watches:
            f.write("\n| 只报告 | 分支 | 已移植 | 最新 |\n|:--|:--|:--|:--|\n")
            for name, _, branch, known, tip in watches:
                f.write(f"| {name} | {branch} | `{known[:12]}` | "
                        + ("（连不上）" if not tip else "`" + tip[:12] + "`" + ("" if tip.startswith(known) else " ⚠ 需重新移植")) + " |\n")
