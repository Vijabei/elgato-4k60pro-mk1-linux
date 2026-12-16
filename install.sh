#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Installer for the mz0380 driver (Elgato Game Capture 4K60 Pro MK.1).
#
#   sudo ./install.sh              install or update (DKMS, audio profile, udev rule), then load
#   sudo ./install.sh --no-load    install, but do not load the module now
#   sudo ./install.sh --yes        do not ask before installing packages
#   sudo ./install.sh --uninstall  remove everything this script installed
#        ./install.sh --dry-run    only show what would be done (no root needed)
#
# The script never changes your boot loader or kernel parameters. If your system needs
# boot parameters (no IOMMU translation), it tells you what to add.

set -euo pipefail

# dkms, modprobe and friends live in sbin, which is not in a normal user's PATH on Debian
PATH=$PATH:/usr/local/sbin:/usr/sbin:/sbin

NAME=mz0380
SRC_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
VERSION=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' "$SRC_DIR/dkms.conf")
KVER=$(uname -r)
ACP_DIR=/usr/share/alsa-card-profile/mixer/profile-sets
PA_DIR=/usr/share/pulseaudio/alsa-mixer/profile-sets
RULE=/etc/udev/rules.d/90-mz0380.rules
WP_DIR=/etc/wireplumber/wireplumber.conf.d
WP_CONF=$WP_DIR/51-mz0380.conf
MOK_PUB=/var/lib/dkms/mok.pub

MODE=install
DRY=0
YES=0
LOAD=1

for arg in "$@"; do
	case "$arg" in
	--uninstall) MODE=uninstall ;;
	--dry-run) DRY=1 ;;
	--yes | -y) YES=1 ;;
	--no-load) LOAD=0 ;;
	-h | --help)
		sed -n '4,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $arg (see --help)" >&2
		exit 2
		;;
	esac
done

if [ -t 1 ]; then
	B=$'\e[1m' R=$'\e[31m' Y=$'\e[33m' G=$'\e[32m' N=$'\e[0m'
else
	B='' R='' Y='' G='' N=''
fi
step() { echo "${B}==> $*${N}"; }
info() { echo "    $*"; }
warn() { echo "${Y}WARNING:${N} $*"; }
die() {
	echo "${R}ERROR:${N} $*" >&2
	exit 1
}
run() {
	if [ "$DRY" = 1 ]; then
		echo "    [dry-run] $*"
	else
		"$@"
	fi
}
ask() {
	[ "$YES" = 1 ] && return 0
	[ "$DRY" = 1 ] && return 0
	local a
	read -r -p "    $1 [Y/n] " a </dev/tty || return 1
	case "$a" in "" | y | Y | yes | j | J | ja) return 0 ;; *) return 1 ;; esac
}

[ -n "$VERSION" ] || die "cannot read PACKAGE_VERSION from $SRC_DIR/dkms.conf"
if [ "$DRY" = 0 ] && [ "$(id -u)" != 0 ]; then
	die "please run with sudo: sudo $0 $*"
fi

# --- card and IOMMU --------------------------------------------------------------------------

CARD_FUNCS=()
for d in /sys/bus/pci/devices/*; do
	if [ "$(cat "$d/vendor" 2>/dev/null)" = 0x12ab ] && [ "$(cat "$d/device" 2>/dev/null)" = 0x0371 ]; then
		CARD_FUNCS+=("$(basename "$d")")
	fi
done

# Prints "translated", "boot-params" or "missing".
dma_protection() {
	local f type
	for f in "${CARD_FUNCS[@]}"; do
		type=$(cat "/sys/bus/pci/devices/$f/iommu_group/type" 2>/dev/null || echo none)
		case "$type" in DMA | DMA-FQ) ;; *)
			if grep -q 'memmap=' /proc/cmdline && grep -q 'cma=' /proc/cmdline; then
				echo boot-params
			else
				echo missing
			fi
			return
			;;
		esac
	done
	echo translated
}

explain_boot_params() {
	cat <<'EOF'
    This system has no IOMMU DMA translation for the card (IOMMU off, missing or iommu=pt).
    The card writes once to memory address 0x60000000 after power-on; the driver therefore
    refuses to load unless one of these is true:
      a) the IOMMU translates DMA (recommended): remove "iommu=pt"/"amd_iommu=off" from the
         kernel command line, on Intel add "intel_iommu=on", enable IOMMU/VT-d in the firmware setup;
      b) or add both kernel parameters:   memmap=4K$0x60000000 cma=256M@0-4G
         (see README, "Requirements", for the escaping of "$" in GRUB/Limine config files).
    This script does not change your boot loader. After changing it, power the machine off
    completely, start it again and run: sudo modprobe mz0380
EOF
}

# --- CachyOS Easy Anti-Cheat kernel ---------------------------------------------------------

# linux-cachyos-eac boots with module.sig_enforce=1 and only loads modules signed when the
# kernel was built, so no self-built (DKMS) module can load on it.
is_eac_kernel() { [[ "$1" =~ (^|-)eac(-|$) ]]; }

check_eac_kernel() {
	if is_eac_kernel "$KVER"; then
		warn "you are running the CachyOS Easy Anti-Cheat kernel ($KVER)."
		info "It only loads modules signed by CachyOS, so this driver cannot load on it."
		info "Reboot into the regular linux-cachyos kernel and run this script again there."
		info "Details: https://wiki.cachyos.org/configuration/easy_anti_cheat/"
		exit 1
	fi
	local k
	for k in /usr/lib/modules/*; do
		if is_eac_kernel "$(basename "$k")"; then
			info "note: the CachyOS Easy Anti-Cheat kernel ($(basename "$k")) is installed. The card"
			info "works only while a regular kernel is booted; the EAC kernel loads no self-built modules."
			break
		fi
	done
}

# --- packages --------------------------------------------------------------------------------

PKGS=()
PM=
detect_pm() {
	if command -v apt-get >/dev/null; then
		PM=apt
	elif command -v pacman >/dev/null; then
		PM=pacman
	elif command -v dnf >/dev/null; then
		PM=dnf
	elif command -v zypper >/dev/null; then
		PM=zypper
	fi
}

headers_pkg() {
	case "$PM" in
	apt) echo "linux-headers-$KVER" ;;
	pacman)
		# the headers package is named after the package that owns the running kernel
		local owner
		owner=$(pacman -Qqo "/usr/lib/modules/$KVER/vmlinuz" 2>/dev/null || true)
		[ -n "$owner" ] && echo "${owner}-headers"
		;;
	dnf) echo "kernel-devel-$KVER" ;;
	zypper) echo "kernel-${KVER##*-}-devel" ;;
	esac
}

kernel_is_clang() {
	grep -qs '^CONFIG_CC_IS_CLANG=y' "/lib/modules/$KVER/build/.config"
}

collect_packages() {
	command -v dkms >/dev/null || PKGS+=(dkms)
	if [ ! -e "/lib/modules/$KVER/build/Makefile" ]; then
		local h
		h=$(headers_pkg)
		if [ -n "$h" ]; then
			PKGS+=("$h")
		else
			die "kernel headers for $KVER are missing and I cannot tell which package provides them. Install them, then run this script again."
		fi
	fi
	command -v make >/dev/null || PKGS+=(make)
}

install_packages() {
	[ ${#PKGS[@]} -eq 0 ] && return 0
	[ -n "$PM" ] || die "missing: ${PKGS[*]} – please install them with your package manager, then run this script again."
	step "Installing packages: ${PKGS[*]}"
	ask "Install these packages with $PM?" || die "cancelled"
	case "$PM" in
	apt) run apt-get install -y "${PKGS[@]}" ;;
	pacman) run pacman -S --needed --noconfirm "${PKGS[@]}" ;;
	dnf) run dnf install -y "${PKGS[@]}" ;;
	zypper) run zypper --non-interactive install "${PKGS[@]}" ;;
	esac
}

clang_tools() {
	# kernels built with clang (e.g. CachyOS) need clang/lld/llvm for modules
	kernel_is_clang || return 0
	local missing=()
	command -v clang >/dev/null || missing+=(clang)
	command -v ld.lld >/dev/null || missing+=(lld)
	command -v llvm-ar >/dev/null || missing+=(llvm)
	[ ${#missing[@]} -eq 0 ] && return 0
	PKGS=("${missing[@]}")
	info "the kernel was built with clang, modules need the same tool chain"
	install_packages
}

# --- module ----------------------------------------------------------------------------------

module_loaded() { [ -d /sys/module/$NAME ]; }

unload_module() {
	module_loaded || return 0
	step "Unloading the running $NAME module"
	if ! run modprobe -r $NAME; then
		die "cannot unload $NAME – close OBS and every other program using the card (also OBS in the system tray), then try again."
	fi
}

remove_dkms() {
	command -v dkms >/dev/null || return 0
	local v
	for v in $(dkms status $NAME 2>/dev/null | sed -n "s|^$NAME/\([^,:]*\).*|\1|p" | sort -u); do
		step "Removing DKMS module $NAME/$v"
		run dkms remove "$NAME/$v" --all || true
	done
}

blacklisted() {
	grep -qsE "^[[:space:]]*blacklist[[:space:]]+$NAME([[:space:]]|$)" /etc/modprobe.d/*.conf /usr/lib/modprobe.d/*.conf
}

secure_boot_on() {
	command -v mokutil >/dev/null && mokutil --sb-state 2>/dev/null | grep -qi 'SecureBoot enabled'
}

check_signing() {
	secure_boot_on || return 0
	step "Secure Boot is on: checking the DKMS signing key"
	if [ ! -f "$MOK_PUB" ]; then
		warn "no DKMS signing key at $MOK_PUB – your distribution may sign modules differently. If loading fails with 'Key was rejected by service', see README (Secure Boot)."
		return 1
	fi
	# mokutil may exit with 1 even when it reports the key (e.g. without root), so only check its output
	local res
	res=$(mokutil --test-key "$MOK_PUB" 2>&1 || true)
	if grep -q 'already enrolled' <<<"$res"; then
		info "key is enrolled"
		return 0
	fi
	warn "the DKMS key $MOK_PUB is not enrolled yet, the module cannot be loaded until it is."
	if ask "Enroll it now? (you choose a one-time password, then reboot and confirm it in the blue MokManager screen)"; then
		run mokutil --import "$MOK_PUB"
		info "now reboot; in MokManager: Enroll MOK → Continue → Yes → password → Reboot."
		info "MokManager waits only about 10 seconds for a key press."
	fi
	return 1
}

do_install() {
	step "Elgato 4K60 Pro MK.1 driver $NAME $VERSION, kernel $KVER"
	check_eac_kernel
	if [ ${#CARD_FUNCS[@]} -eq 0 ]; then
		warn "no card found (PCI 12ab:0371). Installing anyway; the driver will load when the card is present."
	else
		info "card found: ${CARD_FUNCS[*]}"
		[ ${#CARD_FUNCS[@]} -eq 4 ] || warn "expected 4 PCI functions, found ${#CARD_FUNCS[@]}"
	fi

	detect_pm
	collect_packages
	install_packages
	clang_tools

	unload_module
	remove_dkms

	step "Installing the source to /usr/src/$NAME-$VERSION"
	run rm -rf /usr/src/$NAME-*
	run install -d "/usr/src/$NAME-$VERSION"
	run install -m644 "$SRC_DIR/mz0380.c" "$SRC_DIR/Makefile" "$SRC_DIR/dkms.conf" "/usr/src/$NAME-$VERSION/"

	step "Building and installing with DKMS (this takes a moment)"
	run dkms add "$NAME/$VERSION"
	if ! run dkms install "$NAME/$VERSION" -k "$KVER"; then
		die "DKMS build failed – see the make.log path printed above."
	fi
	# Old versions were removed for every kernel, so build for the other installed kernels too
	# (those with headers; the CachyOS EAC kernel cannot load self-built modules anyway).
	local k kv
	for k in /lib/modules/*; do
		kv=$(basename "$k")
		[ "$kv" = "$KVER" ] && continue
		[ -e "$k/build/Makefile" ] || continue
		is_eac_kernel "$kv" && continue
		info "also building for kernel $kv"
		run dkms install "$NAME/$VERSION" -k "$kv" ||
			warn "build for kernel $kv failed – the driver will be missing when that kernel is booted"
	done

	step "Installing the audio profile, udev rule and WirePlumber rule"
	local installed=0
	if [ -d "$ACP_DIR" ]; then
		run install -m644 "$SRC_DIR/mz0380-hdmi.conf" "$ACP_DIR/"
		installed=1
	fi
	if [ -d "$PA_DIR" ]; then
		run install -m644 "$SRC_DIR/mz0380-hdmi.conf" "$PA_DIR/"
		installed=1
	fi
	[ "$installed" = 1 ] || info "neither PipeWire (alsa-card-profile) nor PulseAudio profile directory found – skipped"
	run install -m644 "$SRC_DIR/90-mz0380.rules" "$RULE"
	run udevadm control --reload
	install_wireplumber_rule

	local signing_ok=0
	check_signing && signing_ok=1 || true
	secure_boot_on || signing_ok=1

	local prot
	prot=$(dma_protection)
	if [ ${#CARD_FUNCS[@]} -gt 0 ] && [ "$prot" = missing ]; then
		echo
		warn "the driver is installed but will refuse to load on this system as it is:"
		explain_boot_params
		LOAD=0
	fi

	if [ "$LOAD" = 1 ] && [ ${#CARD_FUNCS[@]} -gt 0 ] && [ "$signing_ok" = 1 ]; then
		if blacklisted; then
			info "$NAME is blacklisted in /etc/modprobe.d – not loading it. Load by hand: sudo modprobe $NAME"
		else
			step "Loading the driver"
			info "the card restarts its HDMI input: the screen connected through it may go black for a few seconds"
			run modprobe $NAME
			if [ "$DRY" = 0 ]; then
				sleep 3
				dmesg | grep " $NAME " | tail -n 8 | sed 's/^/    /' || true
				if ls /sys/bus/pci/drivers/$NAME/ 2>/dev/null | grep -q ':'; then
					echo "${G}Done.${N} Use the video device named in the 'ready:' line above in OBS (Video Capture Device (V4L2))"
					echo "      and the audio source \"Elgato 4K60 Pro MK.1 HDMI\"."
				else
					warn "the module is loaded but did not take the card – see the messages above."
				fi
			fi
		fi
	else
		echo "${G}Installed.${N} The driver loads automatically at the next boot (or now: sudo modprobe $NAME)."
	fi
	info "Updates: git pull, then run this script again. Remove: sudo $0 --uninstall"
}

# WirePlumber 0.5+ reads *.conf from $WP_DIR; 0.4 used Lua scripts (rule not needed for capture
# itself, only against stuttering when the card's audio is played back live).
install_wireplumber_rule() {
	local v
	v=$(wireplumber --version 2>/dev/null | sed -n 's/.*libwireplumber \([0-9]*\.[0-9]*\).*/\1/p' | head -n 1)
	if [ -z "$v" ]; then
		info "WirePlumber not found – audio latency rule skipped"
		return
	fi
	if [ "${v%%.*}" = 0 ] && [ "${v#*.}" -lt 5 ]; then
		info "WirePlumber $v is older than 0.5 – audio latency rule skipped (live monitoring may stutter)"
		return
	fi
	run install -d "$WP_DIR"
	run install -m644 "$SRC_DIR/51-mz0380.conf" "$WP_CONF"
	info "WirePlumber rule installed; it takes effect after the next login"
	info "(or now, as your normal user: systemctl --user restart wireplumber)"
}

do_uninstall() {
	step "Removing $NAME"
	unload_module
	remove_dkms
	run rm -rf /usr/src/$NAME-*
	run rm -f "$RULE" "$ACP_DIR/mz0380-hdmi.conf" "$PA_DIR/mz0380-hdmi.conf" "$WP_CONF"
	run udevadm control --reload
	if blacklisted; then
		info "a 'blacklist $NAME' line is still in /etc/modprobe.d – remove it yourself if you no longer need it"
	fi
	[ -f "$MOK_PUB" ] && info "the DKMS signing key ($MOK_PUB) is left in place, other DKMS modules may use it"
	echo "${G}Removed.${N}"
}

case "$MODE" in
install) do_install ;;
uninstall) do_uninstall ;;
esac
