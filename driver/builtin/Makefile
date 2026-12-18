# Unconditional built-in: obj-y, not obj-m.
# No Kconfig / defconfig dependency - the inject step copies this file into
# drivers/nova_bi/ and appends `obj-y += nova_bi/` to drivers/Makefile.
# Result: nova_bi.o is linked straight into vmlinux (Image), never a .ko.
obj-y += nova_bi.o
