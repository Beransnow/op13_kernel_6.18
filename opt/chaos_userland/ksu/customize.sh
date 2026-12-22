#!/system/bin/sh
ui_print "- Installing Chaos Userland Oryon-1 ($MODVER)"
set_perm_recursive "$MODPATH" 0 0 0755 0644
if [ -d "$MODPATH/system/lib64" ]; then
  set_perm_recursive "$MODPATH/system/lib64" 0 0 0755 0644 u:object_r:system_lib_file:s0
fi
ui_print "- Done. Disable module in KSU to instantly revert all libraries."
