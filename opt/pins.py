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
warnings = []


def git(*a, timeout=90):
    return subprocess.run(["git", *a], capture_output=True, text=True, timeout=timeout,
                          env={**os.environ, "GIT_TERMINAL_PROMPT": "0"})


def ls_remote(url, *patterns):
    """{ref: sha} with annotated tags peeled; {} when the remote does not answer"""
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
                    refs[ref[:-3]] = sha	# the commit an annotated tag points to
                else:
                    refs.setdefault(ref, sha)
            return refs
    return {}


def googlesource_branch_tip(url, branch):
    """Gitiles JSON fallback for an ls-remote failure on a googlesource.com URL."""
    endpoint = url.rstrip("/") + "/+log/refs/heads/" + branch + "?format=JSON&n=1"
    try:
        with urllib.request.urlopen(endpoint, timeout=15) as r:
            body = r.read().decode("utf-8", "replace")
    except Exception:
        return None
    if body.startswith(")]}'"):
        body = body.split("\n", 1)[1] if "\n" in body else ""
    try:
        sha = json.loads(body)["log"][0]["commit"]
    except (ValueError, KeyError, IndexError, TypeError):
        return None
    return sha if re.fullmatch(r"[0-9a-f]{40}", sha) else None


def vkey(s):
    return [int(x) if x.isdigit() else x for x in re.split(r"(\d+)", s)]


def resolve_branch(url, branch):
    ref = "refs/heads/" + branch
    sha = ls_remote(url, ref).get(ref)
    if not sha and re.match(r"https://[^/]+\.googlesource\.com(?:/|$)", url):
        sha = googlesource_branch_tip(url, branch)
    return sha, branch


def resolve_tag(url, pattern):
    pats = ["refs/tags/" + pattern]
    if not pattern.endswith("*"):
        pats.append("refs/tags/" + pattern + "^{}")
    refs = ls_remote(url, *pats)
    tags = [r[len("refs/tags/"):] for r in refs if fnmatch.fnmatch(r[len("refs/tags/"):], pattern)]
    if not tags:
        return None, None
    best = max(tags, key=vkey)
    return refs["refs/tags/" + best], best


_prov_cache = {}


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
        raw_url = f"https://raw.githubusercontent.com/{m.group(1)}/{sha}/{path}"
        try:
            with urllib.request.urlopen(raw_url, timeout=15) as resp:
                txt = resp.read().decode("utf-8")
            _prov_cache[key] = txt
            return txt
        except Exception:
            pass
    repo_key = ("_repo", url, sha)
    d = _prov_cache.get(repo_key)
    if not d:
        tmp = tempfile.TemporaryDirectory()
        d = tmp.name
        ok = True
        for a in (("init", "-q"), ("remote", "add", "origin", url),
                  ("fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", sha)):
            if git("-C", d, *a, timeout=180).returncode:
                ok = False
                break
        if not ok:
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
    entries = data if isinstance(data, list) else data.get("repositories", [])
    for e in entries:
        if key in (e.get("component"), e.get("name")):
            return e.get("revision")
    return None


# ---- the pins as fetch.sh has them: path -> (url, sha, how to rewrite) ----
text = open(fetch_sh, encoding="utf-8").read()
pins = {}
for m in re.finditer(r'^(\s*")([^"|]+)\|([^"|]+)\|([0-9a-f]{40})((?:\|[^"]*)?")', text, re.M):
    pins[m.group(2)] = {"url": m.group(3), "sha": m.group(4), "kind": "input"}
m = re.search(r'^fetch_sparse (\S+) (\S+) \\\n\s*([0-9a-f]{40})', text, re.M)
if m:
    pins[m.group(1)] = {"url": m.group(2), "sha": m.group(3), "kind": "sparse"}
for m in re.finditer(r'^([A-Z0-9]+)_URL=(\S+)\n\1_REV=([0-9a-f]{40})', text, re.M):
    path = {"KSU": "src/KernelSU-LKM", "NOMOUNT": "src/nomount"}.get(m.group(1))
    if path:
        pins[path] = {"url": m.group(2), "sha": m.group(3), "kind": "var", "var": m.group(1)}
if len(pins) < 8:
    sys.exit(f"pins: only {len(pins)} pins parsed from scripts/fetch.sh")

# ---- resolve ----
rows, used, watches = [], {}, []
conf = [ln.split("#", 1)[0].split() for ln in open(os.path.join(root, "opt", "pins.conf"), encoding="utf-8")]
for f in conf:
    if not f:
        continue
    name, how, rest = f[0], f[1], f[2:]
    if how == "watch":
        if mode == "upstream":
            continue
        url, branch, known = rest
        tip, _ = resolve_branch(url, branch)
        watches.append((name, url, branch, known, tip))
        continue
    if name not in pins:
        warnings.append(f"{name}: not pinned in scripts/fetch.sh, skipped")
        continue
    p = pins[name]
    sha = label = None
    if mode == "upstream":
        sha, label = p["sha"], "upstream"
    elif how == "branch":
        sha, label = resolve_branch(p["url"], rest[0])
    elif how == "tag":
        sha, label = resolve_tag(p["url"], rest[0])
    elif how == "ref8550":
        ref = used.get("ref_8550")
        if ref:
            sha = provenance(pins["ref_8550"]["url"], ref, rest[0], rest[1])
            label = f"ref_8550 {rest[0].rsplit('/', 1)[-1]}"
    elif how == "upstream":
        sha, label = p["sha"], "upstream"
    else:
        sys.exit(f"pins: {name}: unknown way {how}")
    if not sha or not re.fullmatch(r"[0-9a-f]{40}", sha):
        if mode == "follow":
            local_sha = None
            if os.path.exists(os.path.join(root, name, ".git")):
                try:
                    r = git("-C", os.path.join(root, name), "rev-parse", "HEAD", timeout=15)
                    cand = r.stdout.strip()
                    if r.returncode == 0 and re.fullmatch(r"[0-9a-f]{40}", cand):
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
        else:
            warnings.append(f"{name}: could not resolve {how} {' '.join(rest)}: upstream pin kept")
            sha, label = p["sha"], "upstream (unresolved)"
    if mode == "upstream":
        sha = p["sha"]
    used[name] = sha
    rows.append((name, f"{how} {' '.join(rest)}", label, p["sha"], sha))

# ---- rewrite fetch.sh (build-time only) ----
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

# ---- records ----
os.makedirs(os.path.join(root, "src"), exist_ok=True)
with open(os.path.join(root, "src", "pins.lock"), "w", encoding="utf-8") as f:
    f.write("# path\tway\tresolved as\tupstream pin\tused\n")
    for r in rows:
        f.write("\t".join(r) + "\n")

moved = [r for r in rows if r[4] != r[3]]
print(f"pins: mode {mode}: {len(rows)} sources, {len(moved)} past upstream's pin")
for name, way, label, old, sha in rows:
    print(f"  {name:20} {way:44} {old[:12]} -> {sha[:12]}" + ("" if sha == old else f"  ({label})"))
for name, url, branch, known, tip in watches:
    state = "unreachable" if not tip else ("up to date" if tip.startswith(known) else f"moved to {tip[:12]}: port again")
    print(f"  watch {name:14} {branch:28} ported {known[:12]}: {state}")
for w in warnings:
    print(f"::warning::pins: {w}")

summary = os.environ.get("GITHUB_STEP_SUMMARY")
if summary:
    with open(summary, "a", encoding="utf-8") as f:
        f.write(f"### 外部源码（opt/pins.conf，pins={mode}）\n\n| 源码 | 方式 | 上游锁定 | 本次使用 |\n|:--|:--|:--|:--|\n")
        for name, way, label, old, sha in rows:
            f.write(f"| {name} | {way} | `{old[:12]}` | `{sha[:12]}`{'' if sha == old else ' ⬆ ' + label} |\n")
        if watches:
            f.write("\n| 只报告 | 分支 | 已移植 | 最新 |\n|:--|:--|:--|:--|\n")
            for name, url, branch, known, tip in watches:
                f.write(f"| {name} | {branch} | `{known[:12]}` | "
                        + ("（连不上）" if not tip else "`" + tip[:12] + "`" + ("" if tip.startswith(known) else " ⚠ 需重新移植")) + " |\n")
