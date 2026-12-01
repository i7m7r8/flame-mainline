### AnyKernel3 Ramdisk Mod Script
## flame-mainline for Redmi 14C 5G (flame)
## Built by CI run #{{RUN}}, commit {{SHA7}}
## Installs the mainline kernel payload (EL1 shim + Image + DTB) into the
## CURRENT slot's boot partition and replaces /init with the patched one
## (module-load abort removed). Everything else in the ramdisk is kept
## exactly as it is on the phone.

### AnyKernel setup
# global properties
properties() { '
kernel.string=flame-mainline 7.3.6 (run #{{RUN}}, {{SHA7}}) for Redmi 14C 5G
do.devicecheck=1
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
device.name1=flame
device.name2=flame_in
device.name3=
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties


### AnyKernel install
## boot files attributes
boot_attributes() {
set_perm_recursive 0 0 755 644 $RAMDISK/*;
set_perm_recursive 0 0 750 750 $RAMDISK/init* $RAMDISK/sbin;
} # end attributes

# boot shell variables
BLOCK=auto;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

ui_print " ";
ui_print "flame-mainline 7.3.6 - experimental mainline kernel";
ui_print "Flashing the CURRENT slot only. The other slot stays untouched";
ui_print "as your way back. If it does not boot, report what you see:";
ui_print "colour bars, panel text, boot animation, or the 6s reboot.";
ui_print " ";

# boot install
dump_boot; # unpacks the current boot.img ramdisk; ramdisk/init in this
           # zip (the patched /init) overwrites the phone's /init

write_boot; # repacks with the new kernel payload and patched /init
## end boot install
