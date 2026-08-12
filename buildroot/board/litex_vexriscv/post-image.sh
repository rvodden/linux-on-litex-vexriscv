#!/bin/bash

set -e

BOARD_DIR="$(dirname $0)"
GENIMAGE_CFG="${BOARD_DIR}/genimage.cfg"
GENIMAGE_TMP="${BUILD_DIR}/genimage.tmp"

# Buildroot does not export BR2_EXTERNAL_*_PATH via EXTRA_ENV; it only reaches
# us if the tree was registered with BR2_EXTERNAL= on the make command line.
# Unset, it silently expands to "" and every path below becomes /../images/...
: "${BR2_EXTERNAL_LITEX_VEXRISCV_PATH:?is unset - re-run make with BR2_EXTERNAL=<path to linux-on-litex-vexriscv/buildroot>}"

LINUX_ON_VEXRISCV_OUT_DIR=$BR2_EXTERNAL_LITEX_VEXRISCV_PATH/../images
DST_DTB=$LINUX_ON_VEXRISCV_OUT_DIR/rv32.dtb
DST_OPENSBI=$LINUX_ON_VEXRISCV_OUT_DIR/opensbi.bin
DST_IMAGE=$LINUX_ON_VEXRISCV_OUT_DIR/Image
DST_ROOTFS_CPIO=$LINUX_ON_VEXRISCV_OUT_DIR/rootfs.cpio
DST_ROOTFS_CPIO_GZ=$LINUX_ON_VEXRISCV_OUT_DIR/rootfs.cpio.gz
DST_ROOTFS_EXT4=$LINUX_ON_VEXRISCV_OUT_DIR/rootfs.ext4

rm -f $DST_OPENSBI $DST_ROOTFS_CPIO $DST_ROOTFS_CPIO_GZ $DST_ROOTFS_EXT4 $DST_IMAGE
ln -s $BINARIES_DIR/fw_jump.bin $DST_OPENSBI
ln -s $BINARIES_DIR/Image $DST_IMAGE
ln -s $BINARIES_DIR/rootfs.cpio $DST_ROOTFS_CPIO
if [ -e $BINARIES_DIR/rootfs.cpio.gz ]; then
	ln -s $BINARIES_DIR/rootfs.cpio.gz $DST_ROOTFS_CPIO_GZ
else
	gzip -c $BINARIES_DIR/rootfs.cpio > $DST_ROOTFS_CPIO_GZ
fi
ln -s $BINARIES_DIR/rootfs.ext4 $DST_ROOTFS_EXT4

if [ ! -e $DST_DTB ]; then
	echo ""
	echo "Warning: missing file $DST_DTB"
	echo "a dummy file will be created"
	echo "must be replaced manually by required rv32.dtb"
	echo ""
	touch $DST_DTB
fi

if [ -e $DST_DTB ]; then
	# genimage creates GENIMAGE_TMP itself, but not until further down; dtc
	# needs it to exist now, which it does not on a clean output/ tree.
	mkdir -p "${GENIMAGE_TMP}"
	DTB_DTS=${GENIMAGE_TMP}/rv32.dts
	dtc -I dtb -O dts -o $DTB_DTS $DST_DTB
	DTB_DIRTY=

	# We configure the network with userspace DHCP (busybox udhcpc, enabled by
	# BR2_SYSTEM_DHCP), so the static "ip=" bootarg is unwanted. LiteX emits it
	# unconditionally whenever the SoC has localip constants -- see
	# litex_json2dts_linux.py:78, which offers no way to suppress it. Worse, it
	# is silently inert without CONFIG_IP_PNP: the kernel prints "Unknown kernel
	# command line parameters" and hands it to userspace, so it reads as
	# meaningful network config while doing nothing. Strip it.
	if grep -q 'bootargs.*[^a-z]ip=' $DTB_DTS; then
		sed -i -E 's/([[:space:]])ip=[^" ]*//' $DTB_DTS
		DTB_DIRTY=1
	fi

	INITRD_START=$(sed -n -E 's/.*linux,initrd-start[[:space:]]*=[[:space:]]*<([^>]+)>.*/\1/p' $DTB_DTS | head -n 1)
	if [ -n "$INITRD_START" ]; then
		# -L is required: when buildroot produces rootfs.cpio.gz itself we
		# symlink to it above, and a bare stat would return the length of
		# the symlink's target path instead of the file size.
		INITRD_SIZE=$(stat -Lc%s $DST_ROOTFS_CPIO_GZ)
		INITRD_END=$(printf "0x%x" $((INITRD_START + INITRD_SIZE)))
		sed -i -E "s/(linux,initrd-end[[:space:]]*=[[:space:]]*<)0x[0-9a-fA-F]+(>)/\1${INITRD_END}\2/" $DTB_DTS
		DTB_DIRTY=1
	fi

	if [ -n "$DTB_DIRTY" ]; then
		dtc -I dts -O dtb -o $DST_DTB $DTB_DTS
	fi
fi

# Pass an empty rootpath. genimage makes a full copy of the given rootpath to
# ${GENIMAGE_TMP}/root so passing TARGET_DIR would be a waste of time and disk
# space. We don't rely on genimage to build the rootfs image, just to insert a
# pre-built one in the disk image.

trap 'rm -rf "${ROOTPATH_TMP}"' EXIT
ROOTPATH_TMP="$(mktemp -d)"

rm -rf "${GENIMAGE_TMP}"

genimage \
    --rootpath "${ROOTPATH_TMP}"   \
    --tmppath "${GENIMAGE_TMP}"    \
    --inputpath "${LINUX_ON_VEXRISCV_OUT_DIR}"  \
    --outputpath "${LINUX_ON_VEXRISCV_OUT_DIR}" \
    --config "${GENIMAGE_CFG}"

exit $?
