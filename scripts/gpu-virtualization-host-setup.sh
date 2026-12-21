#!/bin/bash
# Prepare a Linux host for GPU virtualization in a Windows guest using virtio-gpu Venus
# (shared host GPU, no VFIO passthrough). Run as root; --check only reports.
#
# Reference setup: QEMU virtio-vga-gl with blob/hostmem/venus + egl-headless + Windows vgpu3d.
# See docs/GPU-VIRTUALIZATION.md for the complete checklist and rollback.
set -euo pipefail

CHECK=0
[[ ${1:-} == --check ]] && CHECK=1
if [[ $CHECK -eq 0 && ${EUID:-$(id -u)} -ne 0 ]]; then
    echo "Please run with sudo: sudo bash $0 [--check]" >&2
    exit 1
fi
if [[ $CHECK -eq 1 && ${EUID:-$(id -u)} -ne 0 ]]; then
    echo "[note] --check without root cannot read /etc/libvirt/qemu.conf or change anything."
fi

ok()   { printf '  [ok]   %s\n' "$*"; }
todo() { printf '  [todo] %s\n' "$*"; }
warn() { printf '  [warn] %s\n' "$*"; }

RENDERNODE="${WF_RENDERNODE:-/dev/dri/renderD128}"
HOSTMEM="${WF_HOSTMEM:-4G}"
QEMU_CONF=/etc/libvirt/qemu.conf
BACKUP="${QEMU_CONF}.bak-winferry-venus"
AA_LOCAL=/etc/apparmor.d/local/abstractions/libvirt-qemu
CHANGED_SEEN=0
RESTART_LIBVIRT=0

echo "== 1. QEMU / virglrenderer / host Vulkan"
if command -v qemu-system-x86_64 >/dev/null 2>&1; then
    PROPS=$(qemu-system-x86_64 -device virtio-vga-gl,help 2>/dev/null || true)
    for p in blob= hostmem= venus=; do
        if grep -q -- "$p" <<<"$PROPS"; then ok "QEMU virtio-vga-gl supports $p"; else todo "QEMU virtio-vga-gl lacks $p (need QEMU >= 9.2 built with virglrenderer)"; fi
    done
    qemu-system-x86_64 -device help 2>/dev/null | grep -q 'virtio-vga-gl' && ok "QEMU has virtio-vga-gl device" || todo "QEMU has no virtio-vga-gl device"
else
    todo "qemu-system-x86_64 not found (install qemu-system-x86)"
fi

if [[ -x /usr/libexec/virgl_render_server ]] || compgen -G '/usr/lib/*/virgl_render_server' >/dev/null; then
    ok "virgl_render_server exists (virglrenderer built with Venus)"
else
    todo "virgl_render_server missing: virglrenderer was built without Venus or package is too old"
fi
VGA_GL_MOD=$(find /usr/lib /usr/lib64 /usr/libexec -name 'hw-display-virtio-vga-gl.so' 2>/dev/null | head -1 || true)
GPU_GL_MOD=$(find /usr/lib /usr/lib64 /usr/libexec -name 'hw-display-virtio-gpu-gl.so' 2>/dev/null | head -1 || true)
if [[ -n $VGA_GL_MOD || -n $GPU_GL_MOD ]]; then
    ok "QEMU GL modules: ${VGA_GL_MOD:-none} ${GPU_GL_MOD:-none}"
    if { [[ -n $VGA_GL_MOD ]] && ldd "$VGA_GL_MOD" 2>/dev/null | grep -q virglrenderer; } || \
       { [[ -n $GPU_GL_MOD ]] && ldd "$GPU_GL_MOD" 2>/dev/null | grep -q virglrenderer; }; then
        ok "QEMU GL display module links libvirglrenderer"
    else
        warn "QEMU GL display modules do not show libvirglrenderer in ldd"
    fi
else
    todo "QEMU GL display modules (hw-display-virtio-*-gl.so) not found"
fi

if [[ -e $RENDERNODE ]]; then
    ok "render node $RENDERNODE present"
else
    todo "render node $RENDERNODE missing; available: $(ls /dev/dri/renderD* 2>/dev/null | tr '\n' ' ')"
    RENDERNODE=$(ls /dev/dri/renderD* 2>/dev/null | head -1 || true)
fi

if command -v vulkaninfo >/dev/null 2>&1; then
    VOUT=$(vulkaninfo 2>/dev/null || true)
    for ext in VK_EXT_external_memory_dma_buf VK_EXT_image_drm_format_modifier VK_KHR_external_memory_fd; do
        if grep -q "$ext" <<<"$VOUT"; then ok "host Vulkan exposes $ext"; else todo "host Vulkan lacks $ext (Venus needs it)"; fi
    done
    vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|driverName|apiVersion' | head -6 | sed 's/^/    /'
else
    todo "vulkaninfo not installed (package vulkan-tools); cannot verify host Vulkan extensions"
fi

echo "== 2. libvirt QEMU user and render-node access"
QEMU_USER=""
for u in libvirt-qemu qemu libvirt; do
    if id "$u" >/dev/null 2>&1; then QEMU_USER="$u"; break; fi
done
if [[ -z $QEMU_USER ]]; then
    todo "could not find libvirt QEMU user (libvirt-qemu/qemu/libvirt)"
else
    ok "libvirt QEMU user: $QEMU_USER"
    if id -nG "$QEMU_USER" | tr ' ' '\n' | grep -qx render; then
        ok "$QEMU_USER is in group render"
    else
        todo "$QEMU_USER is NOT in group render"
        if [[ $CHECK -eq 0 ]]; then
            usermod -aG render "$QEMU_USER"
            ok "added $QEMU_USER to group render (restart libvirtd/VM to take effect)"
            CHANGED_SEEN=1; RESTART_LIBVIRT=1
        fi
    fi
fi

echo "== 3. seccomp_sandbox = 0 in $QEMU_CONF"
if [[ ! -r $QEMU_CONF ]]; then
    todo "cannot read $QEMU_CONF without root; re-run with sudo to apply/check"
elif grep -Eq '^[[:space:]]*seccomp_sandbox[[:space:]]*=[[:space:]]*0([[:space:]]|$)' "$QEMU_CONF"; then
    ok "seccomp_sandbox = 0 already set"
else
    todo "seccomp_sandbox is not 0 (QEMU -sandbox blocks the Venus render server)"
    if [[ $CHECK -eq 0 ]]; then
        [[ -e $BACKUP ]] || cp -a "$QEMU_CONF" "$BACKUP"
        if grep -Eq '^[[:space:]]*#?[[:space:]]*seccomp_sandbox[[:space:]]*=' "$QEMU_CONF"; then
            sed -i -E 's|^[[:space:]]*#?[[:space:]]*seccomp_sandbox[[:space:]]*=.*|seccomp_sandbox = 0|' "$QEMU_CONF"
        else
            printf '\nseccomp_sandbox = 0\n' >> "$QEMU_CONF"
        fi
        ok "set seccomp_sandbox = 0 (backup: $BACKUP)"
        CHANGED_SEEN=1; RESTART_LIBVIRT=1
    fi
fi

echo "== 4. AppArmor / SELinux access to $RENDERNODE"
if command -v getenforce >/dev/null 2>&1 && [[ "$(getenforce 2>/dev/null || true)" == Enforcing ]]; then
    warn "SELinux is Enforcing; add an allow rule for QEMU to start the Venus render server in its own process group"
    warn "  (see vgpu3d docs: allow svirt_t self:process setpgid, and allow render node access)"
elif [[ -d /etc/apparmor.d ]]; then
    BASE=$(basename "$RENDERNODE")
    AA_RULES=(
        "/dev/dri/renderD* rw,"
        "/usr/libexec/virgl_render_server ix,"
        "/sys/devices/ r,"
        "/sys/devices/** r,"
        "/sys/class/drm/ r,"
        "/sys/class/drm/** r,"
        "/usr/share/libdrm/** r,"
        "/etc/vulkan/ r,"
        "/etc/vulkan/** r,"
        "/usr/share/vulkan/ r,"
        "/usr/share/vulkan/** r,"
        "/var/lib/libvirt/qemu/domain-*/** rwk,"
    )
    if [[ -r $AA_LOCAL ]] && grep -q "$BASE" "$AA_LOCAL" \
       && grep -Fqx "/usr/libexec/virgl_render_server ix," "$AA_LOCAL" \
       && grep -Fqx "/usr/share/libdrm/** r," "$AA_LOCAL" \
       && grep -Fqx "/sys/devices/** r," "$AA_LOCAL" \
       && grep -Fqx "/etc/vulkan/ r," "$AA_LOCAL" \
       && grep -Fqx "/var/lib/libvirt/qemu/domain-*/** rwk," "$AA_LOCAL"; then
        ok "AppArmor local include already allows $RENDERNODE, virgl_render_server, libdrm/Vulkan and domain cache"
    else
        todo "AppArmor local include needs render node, virgl_render_server exec and domain cache rules"
        if [[ $CHECK -eq 0 ]]; then
            mkdir -p "$(dirname "$AA_LOCAL")"
            touch "$AA_LOCAL"
            if ! grep -q "WinFerry GPU virtualization" "$AA_LOCAL"; then
                printf '\n# WinFerry GPU virtualization (virtio-gpu Venus / egl-headless)\n' >> "$AA_LOCAL"
            fi
            for rule in "${AA_RULES[@]}"; do
                grep -Fqx -- "$rule" "$AA_LOCAL" || printf '%s\n' "$rule" >> "$AA_LOCAL"
            done
            if command -v systemctl >/dev/null 2>&1; then systemctl reload apparmor >/dev/null 2>&1 || true; fi
            ok "updated $AA_LOCAL (render node, virgl_render_server, DRM sysfs, mesa shader cache) and reloaded AppArmor"
        fi
    fi
else
    ok "no AppArmor/SELinux enforcement detected"
fi

echo "== 5. restart libvirt"
if [[ $CHECK -eq 1 ]]; then
    todo "if any step above is [todo], re-run: sudo bash $0"
else
    if systemctl is-active --quiet libvirtd 2>/dev/null; then
        systemctl restart libvirtd && ok "libvirtd restarted"
    elif systemctl is-active --quiet virtqemud 2>/dev/null; then
        systemctl restart virtqemud && ok "virtqemud restarted"
    elif [[ $RESTART_LIBVIRT -eq 1 || $CHANGED_SEEN -eq 1 ]]; then
        warn "could not determine active libvirt daemon; restart it manually before starting the VM"
    else
        ok "no libvirt restart needed"
    fi
fi

echo
echo "Host-side checks done. Render node: $RENDERNODE, suggested hostmem: $HOSTMEM"
echo "Next (do NOT apply to the running Win10 VM until Windows 11 + backup/free disk are ready):"
echo "  virsh dumpxml win10-phys > /var/backups/win10-phys-pre-venus.xml"
echo "  python3 scripts/gpu-virtualization-patch-domain.py /var/backups/win10-phys-pre-venus.xml /tmp/win10-venus.xml --hostmem $HOSTMEM --rendernode $RENDERNODE"
echo "  virt-xml-validate /tmp/win10-venus.xml domain"
echo "See docs/GPU-VIRTUALIZATION.md for the guest (Windows 11 + vgpu3d) and rollback steps."
