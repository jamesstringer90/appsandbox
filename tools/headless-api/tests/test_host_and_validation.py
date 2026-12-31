"""
No-VM checks (run once by the harness): (1) host cores/RAM cross-checked against
the exact OS calls the daemon makes (Win32 on Windows, sysctl on macOS);
(2) create-input-validation rejections -- all rejected before any VM is built,
matching the GUI's JS guards for THIS host platform; (3) capability gates:
snapshots/templates are advertised in version()["capabilities"] and their
routes return 501 where unsupported. The per-VM edit-validation +
duplicate-name paths live in vm_lifecycle.py.
"""
import sys, os, subprocess
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))  # for asb.py (parent dir)
import asb

IS_MAC = sys.platform == "darwin"

c = asb.connect()
_fails = []
def check(label, cond, detail=""):
    print(("  PASS  " if cond else "  FAIL  ") + label + (("   " + detail) if detail else ""), flush=True)
    if not cond:
        _fails.append(label + (("  (" + detail + ")") if detail else ""))
def msg(body):
    return (body.get("error", {}) or {}).get("message", "")


if IS_MAC:
    def os_cores():
        return int(subprocess.check_output(["sysctl", "-n", "hw.physicalcpu"]).strip())
    def os_ram_mb():
        return int(subprocess.check_output(["sysctl", "-n", "hw.memsize"]).strip()) // (1024 * 1024)
else:
    import ctypes

    class SYSTEM_INFO(ctypes.Structure):
        _fields_ = [("wProcessorArchitecture", ctypes.c_ushort), ("wReserved", ctypes.c_ushort),
                    ("dwPageSize", ctypes.c_ulong), ("lpMinimumApplicationAddress", ctypes.c_void_p),
                    ("lpMaximumApplicationAddress", ctypes.c_void_p), ("dwActiveProcessorMask", ctypes.c_void_p),
                    ("dwNumberOfProcessors", ctypes.c_ulong), ("dwProcessorType", ctypes.c_ulong),
                    ("dwAllocationGranularity", ctypes.c_ulong), ("wProcessorLevel", ctypes.c_ushort),
                    ("wProcessorRevision", ctypes.c_ushort)]
    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
    def os_cores():
        si = SYSTEM_INFO(); ctypes.windll.kernel32.GetSystemInfo(ctypes.byref(si)); return int(si.dwNumberOfProcessors)
    def os_ram_mb():
        m = MEMORYSTATUSEX(); m.dwLength = ctypes.sizeof(m)
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)); return int(m.ullTotalPhys // (1024 * 1024))


print("=== host info vs the real machine ===")
host = c.host()
check("hostCores matches the OS", host["hostCores"] == os_cores(), "daemon=%s os=%s" % (host["hostCores"], os_cores()))
check("hostRamMb matches the OS", host["hostRamMb"] == os_ram_mb(), "daemon=%s os=%s" % (host["hostRamMb"], os_ram_mb()))
check("vmCores / vmRamMb present and >= 0", host.get("vmCores", -1) >= 0 and host.get("vmRamMb", -1) >= 0)
v = c.version()
check("version product == AppSandbox", v.get("product") == "AppSandbox")
caps = v.get("capabilities", {})
check("capabilities advertised", isinstance(caps.get("snapshots"), bool) and isinstance(caps.get("templates"), bool), "%s" % caps)
images = host.get("cachedImages", {})
check("cached image directory and download dates", isinstance(images.get("directory"), str)
      and all(isinstance(images.get(os_type), int) for os_type in caps["guestOs"]))
if caps.get("templates"):
    templates = c.templates(include_building=True)
    check("template list separates active builds", all(t["ready"] for t in c.templates())
          and all(t["ready"] != t["building"] for t in templates))
    resources = c.list() + templates
    check("image progress available for VMs and templates", all(
        {"imageStage", "downloadKbps", "downloadEta", "progress", "vhdxStaging"} <= item.keys()
        for item in resources))
    if v.get("hostOs") == "Windows":
        check("staging ends with disk creation", all(
            item["building"] or item["vhdxStaging"] is False for item in resources))
else:
    check("templates route -> 501", c._req("GET", "/templates")[0] == 501)

print("\n=== create-input validation (rejected before any build) ===")
if IS_MAC:
    MAC = dict(osType="macos27", adminUser="user", adminPass="test123")
    CASES = [
        ("missing name",              dict(MAC, name=""),                          "name is required"),
        ("name > 63 chars",           dict(MAC, name="a" * 64),                    "63 characters"),
        ("illegal name chars",        dict(MAC, name="bad name"),                  "letters, digits"),
        ("name all digits",           dict(MAC, name="12345"),                     "only digits"),
        ("name leading hyphen",       dict(MAC, name="-bad"),                      "hyphen"),
        ("reserved username",         dict(MAC, name="okname", adminUser="root"),  "reserved"),
        ("username > 63 bytes",       dict(MAC, name="okname", adminUser="a" * 64), "63 UTF-8 bytes"),
        ("username only dots",        dict(MAC, name="okname", adminUser=".."),    "cannot be . or .."),
        ("odd RAM",                   dict(MAC, name="okname", ramMb=4097),        "2 MB-aligned"),
        ("negative RAM",              dict(MAC, name="okname", ramMb=-2),          ""),
        ("macOS RAM < framework min", dict(MAC, name="okname", ramMb=2),           "for a macOS VM"),
        ("disk < 16 GB",              dict(MAC, name="okname", hddGb=15),          "at least 16"),
        # Below the recommendations: accepted, so the later networkMode check is what rejects these.
        ("small RAM and disk pass",   dict(MAC, name="okname", ramMb=4094, hddGb=63, networkMode=9), "networkMode"),
        ("gpuMode out of range",      dict(MAC, name="okname", gpuMode=9),         "gpuMode"),
        ("networkMode out of range",  dict(MAC, name="okname", networkMode=9),     "networkMode"),
        ("sshDeployKey w/o ssh",      dict(MAC, name="okname", sshDeployKey=True), "requires sshEnabled"),
    ]
else:
    WIN = dict(osType="windows11", imagePath="x.iso", adminUser="user", adminPass="test123")
    LIN = dict(osType="ubuntu2604lts", imagePath="x.iso", adminUser="user", adminPass="test123")
    CASES = [
        ("missing name",              dict(WIN, name=""),                          "name is required"),
        ("Windows name > 15 chars",   dict(WIN, name="abcdefghijklmnop"),          "15 characters"),
        ("Linux name uppercase",      dict(LIN, name="UpperName"),                 "lowercase"),
        ("illegal name chars",        dict(WIN, name="bad name"),                  "letters, digits"),
        ("name all digits",           dict(WIN, name="12345"),                     "only digits"),
        ("name leading hyphen",       dict(WIN, name="-bad"),                      "hyphen"),
        ("Linux template (win-only)", dict(LIN, name="oklin", isTemplate=True),    "Windows"),
        ("Linux bad username",        dict(LIN, name="oklin", adminUser="Bad User"), "username"),
        ("Windows reserved username", dict(WIN, name="okwin", adminUser="CON"),    "reserved"),
        ("Windows username > 20",     dict(WIN, name="okwin", adminUser="a" * 21),  "20 characters"),
        ("Linux empty password",      dict(LIN, name="oklin", adminUser="user", adminPass=""), "Password is required"),
        ("odd RAM",                   dict(WIN, name="okwin", ramMb=4097),         "2 MB-aligned"),
        ("negative RAM",              dict(WIN, name="okwin", ramMb=-2),           ""),
        ("disk < 16 GB",              dict(WIN, name="okwin", hddGb=15),           "at least 16"),
        # Below the recommendations: accepted, so the later networkMode check is what rejects these.
        ("small Windows VM passes",   dict(WIN, name="okwin", ramMb=2048, hddGb=32, networkMode=9), "networkMode"),
        ("small Ubuntu VM passes",    dict(LIN, name="oklin", ramMb=2048, hddGb=20, networkMode=9), "networkMode"),
        ("small Omarchy VM passes",   dict(LIN, osType="omarchy", name="oklin", ramMb=2048, hddGb=20, networkMode=9), "networkMode"),
        ("gpuMode out of range",      dict(WIN, name="okwin", gpuMode=9),          "GPU mode"),
        ("networkMode out of range",  dict(WIN, name="okwin", networkMode=9),      "networkMode"),
        ("sshDeployKey w/o ssh",      dict(WIN, name="okwin", sshDeployKey=True),  "requires sshEnabled"),
    ]

before = {v["name"] for v in c.list()}
for label, cfg, sub in CASES:
    code, body = c._req("POST", "/vms", cfg)
    unsupported = (cfg["osType"] not in caps.get("guestOs", []) or
                   (cfg.get("isTemplate") and cfg["osType"] not in caps.get("templateGuestOs", [])))
    expected = 501 if unsupported else 400
    detail_matches = body.get("error", {}).get("code") == "not_supported" if unsupported else sub.lower() in msg(body).lower()
    check("reject: %s" % label, code == expected and detail_matches, "code=%s msg=%r" % (code, msg(body)))
check("no VM created by any invalid request", {v["name"] for v in c.list()} == before)

print("\n" + ("==== STATIC: ALL PASS ====" if not _fails else "==== %d FAIL ====\n  - %s" % (len(_fails), "\n  - ".join(_fails))))
sys.exit(1 if _fails else 0)
