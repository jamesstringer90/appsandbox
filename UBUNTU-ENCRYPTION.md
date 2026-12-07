# Ubuntu disk encryption on Windows

This experimental option applies when creating a new Ubuntu 26.04 desktop VM in the Windows GUI. Existing disks are unchanged.

1. Select a trusted Ubuntu Desktop ISO and set the normal Ubuntu account credentials.
2. Select **Encrypt Ubuntu disk (LUKS2)**. Enter and confirm a separate passphrase of 12–127 printable ASCII characters. Choose a disk size that will last. Automatic disk growth is unavailable for this layout.
3. Save the passphrase outside the VM. AppSandbox has no recovery copy.
4. Enter it in the VM console at boot. Use **Connect** if the console is closed. The early keyboard layout may differ from the desktop layout.
5. Initial setup reboots Ubuntu. Unlock it again. Ubuntu then uses the normal AppSandbox automatic desktop login.

A cold boot requires an interactive unlock, including when started headlessly.

## What is protected

LUKS2 encrypts the root filesystem, including home directories. EFI and `/boot` remain readable. This protects a powered-off disk against disclosure. It does not authenticate boot files or protect against a compromised host, a running guest, memory dumps, saved RAM or files exported to the host. Protect those separately.

AppSandbox builds a disposable Ubuntu installation image using its usual ISO workflow. This requires temporary space for a second copy of the base system. The staging area contains installation files and the normal account password hash. Cleanup deletes files without secure erasure. An interrupted installation can leave staging files behind.

A temporary VM with no network adapter receives the disk passphrase over a VM-specific Hyper-V socket. It uses Ubuntu's cryptsetup and Dracut, copies the base system into a fresh encrypted filesystem and rebuilds the boot image. Only after unmounting the destination and closing the mapping does the host publish the new disk. Encryption failure stops creation. The passphrase is never intentionally written to the manifest, VM settings, command line or boot image.

## Verification

Run `python tools/test_ubuntu_encryption.py` and `node --test tools/test-ubuntu-encryption.js` for isolated checks. For an end-to-end check on Windows, use a disposable VM and a test passphrase.

- Check that the option is absent for Windows guests and off by default for Ubuntu.
- Verify that a wrong passphrase fails, the correct one unlocks both setup boots, and the desktop opens automatically.
- In Ubuntu, inspect `lsblk -f`, `findmnt /` and `sudo cryptsetup status cryptroot`. Expect an encrypted root beneath the mapper and separate EFI and boot partitions.
- Shut down fully, reopen AppSandbox and repeat the unlock. Verify that the desktop display, keyboard and guest agent work.
- Check that a failed installation never publishes the plaintext source as `disk.vhdx`. Verify ordinary Ubuntu creation with encryption off.
