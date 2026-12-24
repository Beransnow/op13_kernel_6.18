#!/usr/bin/env python3
"""Final-link-only initramfs relink (avoids second Full LTO in build_bootimg.sh)."""
import os
import pathlib
import re
import sys

FAST_RELINK_FUNC = r'''relink() {	# relink <initramfs> <image> — op13 fast final link (opt/fast_relink.py)
	local _vmlinux_o="$O/vmlinux.o"
	local _vmlinux_a="$O/vmlinux.a"
	local _vmlinux_o_stat_before _vmlinux_o_stat_after
	local _vmlinux_o_sha_before _vmlinux_o_sha_after
	local _vmlinux_a_stat_before _vmlinux_a_stat_after
	local _vmlinux_a_sha_before _vmlinux_a_sha_after
	local _config_stat_before _config_stat_after
	local _config_sha_before _config_sha_after
	local _obj="$O/usr/initramfs_data.o"
	local _obj_stat_before _obj_stat_after
	local size

	# Must not rewrite .config or re-run LTO
	grep -qxF "CONFIG_CMDLINE=\"$GKI_CMDLINE $CMDLINE\"" "$O/.config" \
		|| { echo "build_bootimg: the command line did not go into the kernel"; exit 1; }
	grep -q '^CONFIG_RD_ZSTD=y' "$O/.config" \
		|| { echo "build_bootimg: CONFIG_RD_ZSTD is not enabled in the kernel config"; exit 1; }
	grep -q '^CONFIG_INITRAMFS_SOURCE=""$' "$O/.config" \
		|| { echo "build_bootimg: CONFIG_INITRAMFS_SOURCE is not empty"; exit 1; }

	_config_stat_before=$(stat -c '%i %y %s' "$O/.config")
	_config_sha_before=$(sha256sum "$O/.config" | cut -d' ' -f1)
	_vmlinux_o_stat_before=$(stat -c '%i %y %s' "$_vmlinux_o")
	_vmlinux_o_sha_before=$(sha256sum "$_vmlinux_o" | cut -d' ' -f1)
	_vmlinux_a_stat_before=$(stat -c '%i %y %s' "$_vmlinux_a")
	_vmlinux_a_sha_before=$(sha256sum "$_vmlinux_a" | cut -d' ' -f1)
	_obj_stat_before=$(stat -c '%i %y %s' "$_obj")

	cat "$1" | zstd -19 > "$O/usr/initramfs_inc_data" \
		|| { echo "build_bootimg: zstd -19 initramfs compression failed"; exit 1; }
	zstd -dc "$O/usr/initramfs_inc_data" | cmp -s - "$1" \
		|| { echo "build_bootimg: zstd round trip of the initramfs failed"; exit 1; }

	"${KMAKE[@]}" "${AFDO[@]}" -j"$J" usr/initramfs_data.o > "$B/relink.log" 2>&1 \
		|| { tail -30 "$B/relink.log"; exit 1; }
	_obj_stat_after=$(stat -c '%i %y %s' "$_obj")
	[ "$_obj_stat_before" != "$_obj_stat_after" ] \
		|| { echo "build_bootimg: usr/initramfs_data.o was not rebuilt"; exit 1; }

	"${KMAKE[@]}" "${AFDO[@]}" -j"$J" Image >> "$B/relink.log" 2>&1 \
		|| { tail -30 "$B/relink.log"; exit 1; }

	if grep -qE '(^|[[:space:]])LD[[:space:]]+vmlinux\.o$' "$B/relink.log"; then
		echo "build_bootimg: relink.log contains LD      vmlinux.o (second Full LTO happened)"; exit 1
	fi
	_vmlinux_o_stat_after=$(stat -c '%i %y %s' "$_vmlinux_o")
	_vmlinux_o_sha_after=$(sha256sum "$_vmlinux_o" | cut -d' ' -f1)
	[ "$_vmlinux_o_stat_before" = "$_vmlinux_o_stat_after" ] \
		&& [ "$_vmlinux_o_sha_before" = "$_vmlinux_o_sha_after" ] \
		|| { echo "build_bootimg: vmlinux.o changed during fast relink (before: $_vmlinux_o_stat_before $_vmlinux_o_sha_before; after: $_vmlinux_o_stat_after $_vmlinux_o_sha_after)"; exit 1; }
	_vmlinux_a_stat_after=$(stat -c '%i %y %s' "$_vmlinux_a")
	_vmlinux_a_sha_after=$(sha256sum "$_vmlinux_a" | cut -d' ' -f1)
	[ "$_vmlinux_a_stat_before" = "$_vmlinux_a_stat_after" ] \
		&& [ "$_vmlinux_a_sha_before" = "$_vmlinux_a_sha_after" ] \
		|| { echo "build_bootimg: vmlinux.a changed during fast relink"; exit 1; }
	_config_stat_after=$(stat -c '%i %y %s' "$O/.config")
	_config_sha_after=$(sha256sum "$O/.config" | cut -d' ' -f1)
	[ "$_config_stat_before" = "$_config_stat_after" ] \
		&& [ "$_config_sha_before" = "$_config_sha_after" ] \
		|| { echo "build_bootimg: .config changed during fast relink"; exit 1; }

	printf 'build_bootimg: fast relink vmlinux.o inode/mtime/sha unchanged: %s %s\n' \
		"$_vmlinux_o_stat_after" "$_vmlinux_o_sha_after" >> "$B/relink.log"

	# the exports and their CRCs must stay what the modules were built against
	cmp -s <(awk -F'\t' '$3 == "vmlinux"' "$B/Module.symvers.before" | sort) <(sort "$O/vmlinux.symvers") \
		|| { echo "build_bootimg: the relinked kernel's exports differ from the modules' build"; exit 1; }
	python3 "$ROOT/src/mkbootimg/mkbootimg.py" --header_version 4 --kernel "$O/arch/arm64/boot/Image" \
		--cmdline "$CMDLINE" -o "$2"
	size=$(stat -c %s "$2")
	echo "build_bootimg: $(basename "$2") $size bytes (boot partition $BOOT_PART)"
	[ "$size" -le "$BOOT_PART" ] || { echo "build_bootimg: $(basename "$2") is larger than the 96 MB boot partition"; exit 1; }
}
'''

COMMON_EDITS = (
    ("src/common/usr/Makefile", "op13 fork: initramfs_data.o final-link only",
     "obj-$(CONFIG_BLK_DEV_INITRD) := initramfs_data.o\n",
     "# op13 fork: initramfs_data.o final-link only (opt/fast_relink.py)\nextra-$(CONFIG_BLK_DEV_INITRD) := initramfs_data.o\n",
     "usr/Makefile: initramfs_data.o -> extra-y (not in vmlinux.a)"),
    ("src/common/scripts/link-vmlinux.sh", 'objs="${objs} usr/initramfs_data.o"',
     '\tobjs="${objs} init/version-timestamp.o"\n',
     '\tobjs="${objs} init/version-timestamp.o"\n\t# op13 fork: final-only initramfs object (opt/fast_relink.py)\n\tobjs="${objs} usr/initramfs_data.o"\n',
     "link-vmlinux.sh: usr/initramfs_data.o added to every vmlinux_link()"),
    ("src/common/scripts/Makefile.vmlinux", "vmlinux.unstripped: usr/initramfs_data.o",
     "vmlinux.unstripped: scripts/link-vmlinux.sh vmlinux.o .vmlinux.export.o $(KBUILD_LDS) FORCE\n\t+$(call if_changed_dep,link_vmlinux)\n",
     "vmlinux.unstripped: scripts/link-vmlinux.sh vmlinux.o .vmlinux.export.o $(KBUILD_LDS) FORCE\n\t+$(call if_changed_dep,link_vmlinux)\n"
     "\n# op13 fork: final native link input outside vmlinux.o (opt/fast_relink.py)\nvmlinux.unstripped: usr/initramfs_data.o\n",
     "Makefile.vmlinux: vmlinux.unstripped depends on usr/initramfs_data.o"),
)


def read(root, rel):
    return (root / rel).read_text(encoding="utf-8")


def write(root, rel, text):
    with open(root / rel, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _patch_idx(root, idx):
    rel, mark, old, new, msg = COMMON_EDITS[idx]
    s = read(root, rel)
    if mark in s:
        return
    if s.count(old) != 1:
        raise SystemExit(f"[fast_relink] {rel}: anchor count {s.count(old)} != 1")
    write(root, rel, s.replace(old, new, 1))
    print(f"[fast_relink] {msg}")


def patch_usr_makefile(root): _patch_idx(root, 0)
def patch_link_vmlinux(root): _patch_idx(root, 1)
def patch_makefile_vmlinux(root): _patch_idx(root, 2)


def patch_build_bootimg(root):
    rel = "scripts/build_bootimg.sh"
    s = read(root, rel)
    if "op13 fast final link" not in s:
        start = s.find("relink() {\t# relink <initramfs> <image>\n")
        if start < 0:
            raise SystemExit("[fast_relink] build_bootimg.sh: relink() anchor not found")
        if s.find("relink() {", start + 1) >= 0:
            raise SystemExit("[fast_relink] build_bootimg.sh: multiple relink() functions")
        end = s.find("\n}\n", start)
        if end < 0:
            raise SystemExit("[fast_relink] build_bootimg.sh: relink() end not found")
        oldfn = s[start:end + 3]
        for needle in ("INITRAMFS_SOURCE", "olddefconfig", "mkbootimg", "Image"):
            if needle not in oldfn:
                raise SystemExit(f"[fast_relink] build_bootimg.sh: relink() missing {needle}")
        s = s[:start] + FAST_RELINK_FUNC + s[end + 3:]
        print("[fast_relink] build_bootimg.sh: relink() -> zero-second-LTO fast path")

    restore = (
        "# back to a kernel without the layer, so the next module build sees the configuration it expects\n"
        '"$C/scripts/config" --file "$O/.config" --set-str INITRAMFS_SOURCE "" --set-str CMDLINE "$GKI_CMDLINE"\n'
        '"${KMAKE[@]}" olddefconfig > /dev/null\n'
    )
    rmark = "op13 fork: config_gki.sh fixed the final CMDLINE/RD_ZSTD"
    if restore in s:
        s = s.replace(restore, f"# {rmark}; INITRAMFS_SOURCE stays empty (opt/fast_relink.py)\n", 1)
        print("[fast_relink] build_bootimg.sh: remove the post-relink .config restore")
    elif rmark not in s:
        raise SystemExit("[fast_relink] build_bootimg.sh: post-relink restore anchor not found")
    write(root, rel, s)


def seed_build_timestamp(root):
    dst = root / "out/.build_timestamp"
    if os.environ.get("KBUILD_BUILD_TIMESTAMP") or dst.exists():
        return
    try:
        text = (root / "out/gki/include/generated/utsversion.h").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return
    m = re.search(r'^#define UTS_VERSION "(.*)"$', text, re.M)
    words = m.group(1).split() if m else []
    ts = " ".join(words[-6:]) if len(words) >= 6 else ""
    if re.fullmatch(r"[A-Z][a-z]{2} [A-Z][a-z]{2} [ 0-9][0-9] [0-9:]{8} [A-Z]+ [0-9]{4}", ts):
        dst.write_text(ts + "\n", encoding="utf-8")
        print(f"[fast_relink] seeded {dst} from existing UTS_VERSION ({ts})")


def main(root):
    patch_usr_makefile(root)
    patch_link_vmlinux(root)
    patch_makefile_vmlinux(root)
    patch_build_bootimg(root)
    seed_build_timestamp(root)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: fast_relink.py <repo-root>")
    main(pathlib.Path(sys.argv[1]).resolve())
