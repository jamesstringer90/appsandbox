"""Exercise the installer protocol without touching block devices."""
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

path = Path(__file__).resolve().parents[1] / "src/backend_win/ubuntu_install.py"
spec = importlib.util.spec_from_file_location("installer", path)
installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installer)


class InstallerTests(unittest.TestCase):
    def provision(self, frame, fail=False):
        self.conn = Mock()
        self.conn.makefile.return_value = io.BytesIO(frame)
        with patch.object(installer, "install_tools"), patch.object(installer, "partition"), \
                patch.object(installer, "run") as self.run, patch.object(installer, "populate") as copy:
            if fail:
                copy.side_effect = RuntimeError("copy failed")
            installer.provision(self.conn)

    def states(self):
        return [call.args[0] for call in self.conn.sendall.call_args_list]

    def test_exact_key_only_on_stdin(self):
        key = b' leading $ " \\ trailing '
        self.provision(key + b"\n")
        self.assertEqual(self.states(), [b"P", b"K", b"C", b"D"])
        self.assertEqual(len(self.run.call_args_list), 2)
        for call in self.run.call_args_list:
            self.assertNotIn(key.decode(), " ".join(call.args))
            self.assertIn("--key-file=-", call.args)
            self.assertEqual(call.kwargs["data"], key)

    def test_truncated_or_invalid_key(self):
        for frame in (b"", b"short\n", b"x" * 128 + b"\n", b"x" * 30):
            with self.assertRaises(ValueError):
                self.provision(frame)
            self.run.assert_not_called()
            self.assertNotIn(b"D", self.states())

    def test_failed_copy_never_publishes(self):
        with self.assertRaises(RuntimeError):
            self.provision(b"temporary key\n", fail=True)
        self.assertNotIn(b"D", self.states())

    def test_boot_files_and_mount_lifetime(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = base / "mnt"
            (base / "run").mkdir()
            (root / "run").mkdir(parents=True)
            mounts = []

            def command(*args):
                if args[0] == "mount":
                    self.assertNotIn("--rbind", args)
                    self.assertNotIn("/run", args[1:-1])
                    mounts.append(args[-1])
                elif args[0] == "umount":
                    self.assertEqual(mounts.pop(), args[-1])
                elif args[0] == "cp":
                    for name in ("etc/systemd/system/appsandbox-firstboot.service.d/install.conf",
                                 "usr/local/lib/appsandbox-install.py"):
                        file = root / name
                        file.parent.mkdir(parents=True)
                        file.touch()
                elif args[:3] == ("chroot", root, "update-grub"):
                    (root / "boot/grub").mkdir()
                    (root / "boot/grub/grub.cfg").write_text("root=UUID=fs rd.luks.uuid=luks-container")
                elif args[0] == "cryptsetup":
                    self.assertEqual(args[1:], ("close", "cryptroot"))
                    self.assertEqual(mounts, [])

            ids = {"/dev/sdb1": "esp", "/dev/sdb2": "boot", "/dev/sdb3": "container",
                   "/dev/mapper/cryptroot": "fs"}
            with patch.object(installer, "Path", side_effect=lambda p: base / p.lstrip("/")), \
                    patch.object(installer, "run", side_effect=command), \
                    patch.object(installer, "uuid", side_effect=ids.get), \
                    patch.object(installer, "output", return_value="crypt"), \
                    patch.object(installer, "os"), patch.object(installer.shutil, "copytree"):
                installer.populate()
            self.assertEqual(mounts, [])
            self.assertEqual((root / "etc/crypttab").read_text(), "cryptroot UUID=container none luks\n")
            self.assertIn("UUID=fs / ext4", (root / "etc/fstab").read_text())
            self.assertIn("--set=root boot", (root / "boot/efi/EFI/ubuntu/grub.cfg").read_text())

    def test_refuse_nonempty_destination(self):
        with patch.object(installer, "output", side_effect=["/dev/sda2", "sda\nsdb", "ext4"]) as output, \
                patch.object(installer, "run") as run:
            with self.assertRaises(RuntimeError):
                installer.partition()
            run.assert_called_once_with("udevadm", "settle")
            output.assert_called_with("wipefs", "--no-act", "--output", "TYPE", "--noheadings", "/dev/sdb")


if __name__ == "__main__":
    unittest.main()
