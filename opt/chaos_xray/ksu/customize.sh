#!/system/bin/sh
ui_print "- Installing chaos-xray v1.0 (Rust + CO-RE eBPF Blackbox)"
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/chaos-xray" 0 0 0755
set_perm "$MODPATH/system/bin/chaos-xray" 0 0 0755
ui_print "- Ready: run 'su -c \"chaos-xray snap 10\"' or 'chaos-xray verify'"
