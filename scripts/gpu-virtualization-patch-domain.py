#!/usr/bin/env python3
"""Patch a libvirt domain XML for virtio-gpu Venus (shared host GPU) on Windows 11 + vgpu3d.

This only edits an XML file; it does NOT define/start a VM. Always keep the original XML for
rollback. Read docs/GPU-VIRTUALIZATION.md first (Windows 11 guest, free disk, test signing).

Usage:
  virsh dumpxml win10-phys > /tmp/win10-phys-backup.xml
  python3 scripts/gpu-virtualization-patch-domain.py /tmp/win10-phys-backup.xml /tmp/win10-venus.xml \
      [--hostmem 4G] [--rendernode /dev/dri/renderD128]
  virt-xml-validate /tmp/win10-venus.xml domain
"""
import argparse
import sys
import xml.etree.ElementTree as ET

QEMU_NS = "http://libvirt.org/schemas/domain/qemu/1.0"
ET.register_namespace("qemu", QEMU_NS)


def q(tag):
    return f"{{{QEMU_NS}}}{tag}"


def find(parent, tag, **attrs):
    for el in parent.findall(tag):
        if all(el.get(k) == v for k, v in attrs.items()):
            return el
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input_xml")
    ap.add_argument("output_xml")
    ap.add_argument("--hostmem", default="4G", help="virtio-vga-gl.hostmem (default 4G; must fit host RAM)")
    ap.add_argument("--rendernode", default="/dev/dri/renderD128", help="host DRM render node for egl-headless")
    ap.add_argument("--memory-gib", type=int, default=0, help="optionally set guest RAM in GiB (e.g. 8 when hostmem=4G)")
    args = ap.parse_args()

    parser = ET.XMLParser(target=ET.TreeBuilder(insert_comments=True))
    tree = ET.parse(args.input_xml, parser=parser)
    root = tree.getroot()
    if root.tag != "domain":
        sys.exit("input is not a libvirt <domain> XML")

    domain_name = (root.findtext("name") or "?").strip()

    if args.memory_gib > 0:
        kib = str(args.memory_gib * 1024 * 1024)
        for tag in ("memory", "currentMemory"):
            el = root.find(tag)
            if el is not None:
                el.text = kib
                el.set("unit", "KiB")

    # 1. Shared memory backing is required for virtio-gpu blob resources.
    mb = root.find("memoryBacking")
    if mb is None:
        mb = ET.Element("memoryBacking")
        # memoryBacking must appear before vcpu/devices; insert near the beginning.
        root.insert(0, mb)
    src = find(mb, "source")
    if src is None:
        src = ET.SubElement(mb, "source")
    src.set("type", "memfd")
    acc = find(mb, "access")
    if acc is None:
        acc = ET.SubElement(mb, "access")
    acc.set("mode", "shared")
    for old in mb.findall("locked"):
        mb.remove(old)

    # 2. Secure Boot capable but not enforced (vgpu3d is test-signed); SMM on for q35 UEFI.
    features = root.find("features")
    if features is not None:
        smm = features.find("smm")
        if smm is not None:
            smm.set("state", "on")
    os_el = root.find("os")
    if os_el is not None:
        fw = os_el.find("firmware")
        if fw is not None:
            enrolled = find(fw, "feature", name="enrolled-keys")
            if enrolled is not None:
                enrolled.set("enabled", "no")

    # 3. Graphics: SPICE first (viewer), then egl-headless for QEMU's GL/Venus context.
    devices = root.find("devices")
    if devices is None:
        sys.exit("domain has no <devices>")
    spice = find(devices, "graphics", type="spice")
    if spice is None:
        sys.exit("domain has no SPICE <graphics>; add SPICE before using egl-headless")
    for g in list(devices.findall("graphics")):
        if g.get("type") == "egl-headless":
            devices.remove(g)
    egl = ET.Element("graphics", {"type": "egl-headless"})
    gl = ET.SubElement(egl, "gl")
    gl.set("rendernode", args.rendernode)
    # Insert right after the last graphics element that is not our new one (SPICE stays first).
    graphics_all = devices.findall("graphics")
    if graphics_all:
        idx = list(devices).index(graphics_all[-1]) + 1
        devices.insert(idx, egl)
    else:
        devices.insert(0, egl)

    # 4. Video: primary virtio adapter with 3D acceleration (libvirt selects virtio-vga-gl).
    for v in list(devices.findall("video")):
        devices.remove(v)
    video = ET.SubElement(devices, "video")
    model = ET.SubElement(video, "model", {"type": "virtio", "heads": "1", "primary": "yes"})
    ET.SubElement(model, "acceleration", {"accel3d": "yes"})

    # 5. QEMU command line globals: blob + hostmem + venus. Preserve unrelated custom args.
    cmdline = root.find(q("commandline"))
    if cmdline is None:
        cmdline = ET.SubElement(root, q("commandline"))
    existing = [(a.get("value") or "") for a in cmdline.findall(q("arg"))]
    # Rebuild as ordered (flag, value) pairs; drop old -global virtio-vga-gl.* pairs.
    pairs = []
    i = 0
    while i < len(existing):
        if existing[i] == "-global" and i + 1 < len(existing) and "virtio-vga-gl." in existing[i + 1]:
            i += 2
            continue
        pairs.append(existing[i])
        i += 1
    pairs += [
        "-global", "virtio-vga-gl.blob=true",
        "-global", f"virtio-vga-gl.hostmem={args.hostmem}",
        "-global", "virtio-vga-gl.venus=true",
    ]
    for a in list(cmdline.findall(q("arg"))):
        cmdline.remove(a)
    for val in pairs:
        ET.SubElement(cmdline, q("arg"), {"value": val})

    ET.indent(tree, space="  ")
    tree.write(args.output_xml, encoding="UTF-8", xml_declaration=True)
    print(f"Patched domain '{domain_name}' -> {args.output_xml}")
    if args.memory_gib > 0:
        print(f"  guest memory: {args.memory_gib} GiB")
    print(f"  video: virtio (accel3d=yes), graphics: SPICE + egl-headless rendernode={args.rendernode}")
    print(f"  qemu globals: blob=true hostmem={args.hostmem} venus=true")
    print("  Validate before defining: virt-xml-validate " + args.output_xml + " domain")
    print("  This script never defines or restarts the VM.")


if __name__ == "__main__":
    main()
