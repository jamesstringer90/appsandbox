#!/bin/sh
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'cd "$tmp" && rm -f migrate netplan calls fail original 99-appsandbox.yaml 99-appsandbox.yaml.nat-backup && cd .. && rmdir "$tmp"' EXIT
sed 's|^cd /etc/netplan .*|cd .|' restore-dhcp.sh > "$tmp/migrate"
if grep -q /etc/netplan "$tmp/migrate"; then exit 1; fi
cd "$tmp"
export PATH="$PWD:$PATH"
printf '%s\n' '#!/bin/sh' 'echo "$1" >> calls' 'test ! -f fail' > netplan
chmod +x netplan
f=99-appsandbox.yaml
unchanged() {
    rc=0
    sh migrate || rc=$?
    test "$rc" = 3
}
unchanged
for renderer in networkd NetworkManager; do
    cat > original <<EOF
network:
  version: 2
  renderer: $renderer
  ethernets:
    appsbnic:
      match: { name: "e*" }
      dhcp4: false
      dhcp6: false
      addresses: ["192.168.42.2/24"]
      routes:
        - to: default
          via: 192.168.42.1
      nameservers:
        addresses: [192.168.42.1, 8.8.8.8]
EOF
    cp original "$f"
    : > calls
    sh migrate
    cmp original "$f.nat-backup"
    grep -q "renderer: $renderer" "$f"
    grep -q 'dhcp4: true' "$f"
    if grep -q '192.168' "$f"; then exit 1; fi
    unchanged
    test "$(cat calls)" = apply
    cp original "$f"
    echo '# customized' >> "$f"
    unchanged
    grep -q customized "$f"
    cp original "$f"
    touch fail
    if sh migrate; then exit 1; fi
    cmp original "$f"
    rm fail
done
echo 'DHCP migration tests passed'
