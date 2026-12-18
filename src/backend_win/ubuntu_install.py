"""Runs only in the disposable, networkless Ubuntu provisioning VM."""
import os
from pathlib import Path
import shutil
import socket
import subprocess
import traceback


def run(*args, data=None):
    subprocess.run(args, input=data, check=True)


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def uuid(device):
    return output("blkid", "-s", "UUID", "-o", "value", device)


def install_tools():
    repo = Path("/opt/appsandbox/local-apt")
    release, = (repo / "dists").iterdir()
    sources = Path("/run/install.list")
    sources.write_text(f"deb [trusted=yes] file:{repo} {release.name} main\n")
    apt = ["apt-get", "-o", f"Dir::Etc::sourcelist={sources}",
           "-o", "Dir::Etc::sourceparts=-", "--no-install-recommends"]
    os.environ["DEBIAN_FRONTEND"] = "noninteractive"
    run(*apt, "update")
    run(*apt, "-y", "install", "cryptsetup", "systemd-cryptsetup", "fdisk", "dosfstools")


def partition():
    # HCS exposes only the boot image and one freshly created blank disk.
    run("udevadm", "settle")
    if output("findmnt", "-no", "SOURCE", "/") != "/dev/sda2":
        raise RuntimeError("Unexpected provisioning root")
    if sorted(output("lsblk", "-dnro", "NAME", "-I", "8").split()) != ["sda", "sdb"]:
        raise RuntimeError("Unexpected disks")
    if output("wipefs", "--no-act", "--output", "TYPE", "--noheadings", "/dev/sdb"):
        raise RuntimeError("Destination is not blank")
    run("sfdisk", "/dev/sdb", data=b"label: gpt\nsize=512M,type=U\nsize=2G,type=L\ntype=CA7D7CCB-63ED-4C53-861C-1742536059CC\n")
    run("udevadm", "settle")
    run("mkfs.vfat", "-F", "32", "/dev/sdb1")
    run("mkfs.ext4", "-q", "/dev/sdb2")


def populate():
    root = Path("/mnt")
    mapper = "/dev/mapper/cryptroot"
    run("mkfs.ext4", "-q", mapper)
    run("mount", mapper, root)
    (root / "boot").mkdir()
    run("mount", "/dev/sdb2", root / "boot")
    # A non-recursive bind omits pseudo-filesystems, the mounted ESP and /mnt.
    Path("/run/source").mkdir()
    run("mount", "--bind", "/", "/run/source")
    run("cp", "-ax", "/run/source/.", root)
    run("umount", "/run/source")
    (root / "etc/systemd/system/appsandbox-firstboot.service.d/install.conf").unlink()
    (root / "usr/local/lib/appsandbox-install.py").unlink()
    esp = root / "boot/efi"
    run("mount", "/dev/sdb1", esp)
    shutil.copytree("/boot/efi/EFI", esp / "EFI", copy_function=shutil.copyfile)
    boot = uuid("/dev/sdb2")
    luks = uuid("/dev/sdb3")
    fs = uuid(mapper)
    (root / "etc/fstab").write_text(
        f"UUID={fs} / ext4 defaults 0 1\nUUID={boot} /boot ext4 defaults 0 2\n"
        f"UUID={uuid('/dev/sdb1')} /boot/efi vfat umask=0077 0 1\n")
    (root / "etc/crypttab").write_text(f"cryptroot UUID={luks} none luks\n")
    # Bind only what the boot tools need. Recursively cloning /run also
    # imports transient systemd credential mounts that cannot be unmounted.
    run("mount", "-t", "tmpfs", "tmpfs", root / "run")
    (root / "run/udev").mkdir()
    binds = ("dev", "proc", "sys", "run/udev")
    for directory in binds:
        run("mount", "--bind", "/" + directory, root / directory)

    def config(path, content):
        dest = root / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(content)

    # Keep the pre-agent console usable after firstboot regenerates GRUB.
    config("etc/default/grub.d/zz-appsandbox-luks.cfg",
           'GRUB_DISABLE_OS_PROBER=true\nGRUB_CMDLINE_LINUX_DEFAULT=""\n'
           f'GRUB_CMDLINE_LINUX="rd.luks.uuid=luks-{luks} console=tty0"\n')
    config("etc/dracut.conf.d/appsandbox.conf",
           'hostonly="no"\nadd_dracutmodules+=" crypt "\n'
           'add_drivers+=" hv_storvsc hv_vmbus hyperv_keyboard dm_crypt "\n'
           'install_items+=" /etc/crypttab "\n')
    kernel = os.uname().release
    run("chroot", root, "dracut", "--force", f"/boot/initrd.img-{kernel}", kernel)
    modules = output("chroot", root, "lsinitrd", "-m", f"/boot/initrd.img-{kernel}")
    if "crypt" not in modules.split():
        raise RuntimeError("Missing initramfs encryption support")
    run("chroot", root, "update-grub")
    grub = (root / "boot/grub/grub.cfg").read_text()
    if luks not in grub or (fs not in grub and mapper not in grub):
        raise RuntimeError("GRUB does not point to encrypted root")
    for directory in ("ubuntu", "BOOT"):
        config(f"boot/efi/EFI/{directory}/grub.cfg",
               f"search --no-floppy --fs-uuid --set=root {boot}\n"
               "set prefix=($root)/grub\nconfigfile $prefix/grub.cfg\n")
    run("udevadm", "settle")
    for directory in reversed(binds):
        run("umount", root / directory)
    for mount in (root / "run", esp, root / "boot", root):
        run("umount", mount)
    run("cryptsetup", "close", "cryptroot")
    os.sync()


def provision(conn):
    conn.sendall(b"P")
    install_tools()
    partition()
    conn.sendall(b"K")
    with conn.makefile("rb") as stream:
        line = stream.readline(129)
        if not line.endswith(b"\n") or not 13 <= len(line) <= 128:
            raise ValueError("Invalid passphrase frame")
        key = line[:-1]
        del line
        run("cryptsetup", "luksFormat", "--batch-mode", "--type", "luks2",
            "--key-file=-", "/dev/sdb3", data=key)
        run("cryptsetup", "open", "--key-file=-", "/dev/sdb3", "cryptroot", data=key)
        del key
    conn.sendall(b"C")
    populate()
    conn.sendall(b"D")
    conn.recv(1)


if __name__ == "__main__":
    run("modprobe", "hv_sock")
    with socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM) as listener:
        listener.bind((socket.VMADDR_CID_ANY, 1))
        listener.listen(1)
        conn, _ = listener.accept()
        with conn:
            try:
                provision(conn)
            except Exception:
                traceback.print_exc()
                conn.sendall(b"E")
                raise
