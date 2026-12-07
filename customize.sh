#!/sbin/sh

set_perm_recursive $MODPATH 0 0 0755 0644
set_perm  $MODPATH/service.sh    0  0  0755
[ -d $MODPATH/bin ] && set_perm_recursive $MODPATH/bin 0 0 0755 0755
