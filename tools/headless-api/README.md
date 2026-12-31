# App Sandbox API, MCP and Python SDK

One local server manages every VM on the host. An AI client can use MCP to
deploy a build, run it over SSH and test the graphical app with a mouse,
keyboard or virtual controller. You can watch each desktop in Swarm Manager
or run the same tests with the viewers closed.

[Connect an MCP client](#mcp) · [MCP tools](#mcp-tools) · [Swarm Manager](#swarm-manager) ·
[File transfers](#file-transfers) · [Desktop input](#desktop-input-and-user-control) ·
[SSH](#streaming-ssh-sessions) · [HTTP routes](#http-routes)

To list VMs from Python, open App Sandbox and run this beside [asb.py](asb.py).
The SDK uses only the Python standard library.

```python
import asb

c = asb.connect()
print(c.version())
for vm in c.list():
    print(vm["id"], vm["name"], vm["state"])
```

## Start AppSandbox

**The regular AppSandbox GUI automatically starts both the API and MCP server.**
Open AppSandbox normally to use either service. Headless mode is optional and
runs the same services without the management window. Swarm Manager and
host monitor discovery require the desktop app.

To run in headless mode, launch the host from an elevated terminal.

Windows: open PowerShell or Windows Terminal with **Run as administrator**, then
run the command below. The headless host must run with administrator privileges
to create and run VMs and serve the local API/MCP endpoints.

```powershell
appsandbox.exe --headless
```

macOS:

```sh
sudo /Applications/AppSandbox.app/Contents/MacOS/AppSandbox --headless
```

| Host | Requirements |
|---|---|
| Windows | Windows 11 build 22000 or newer, the matching x64 or ARM64 AppSandbox build, administrator privileges, and the Virtual Machine Platform feature |
| macOS | macOS 27 or newer on Apple silicon, virtualization support, and elevation through `sudo` for a direct headless launch |

On macOS, a `sudo` launch uses the invoking user's VM registry and restore-image
cache. For native macOS VMs, launch from the logged-in user's session with their
login keychain unlocked. A separate root security session can prevent macOS
installation or startup. Headless mode does not remove this requirement.

VMs run graphical guest desktops; screenshots and desktop automation do not
require an open viewer window.

## Connect and discover capabilities

The services listen on `127.0.0.1`. AppSandbox writes the selected endpoint and a
per-run bearer token to `host.json`:

| Host | Discovery file |
|---|---|
| Windows | `%ProgramData%\AppSandbox\host.json` |
| macOS | `~/Library/Application Support/AppSandbox/host.json` |

The file contains `endpoint`, `port`, `token`, `pid`, `version`, `apiVersion`,
`mcpEndpoint`, and `mcpTransport`. Read it after starting AppSandbox so clients
use the current connection details. Treat the token like a password.
A connected client can control VMs and access files on the host. Keep
`host.json` and its contents out of prompts, logs and source control.

### Python

Copy `asb.py` next to your script or add `tools/headless-api` to your Python
path. It uses only the Python standard library.

```python
import asb

c = asb.connect()
print(c.host())
print(c.version()["capabilities"])
```

`asb.connect()` discovers the running host and checks that it responds. An
explicit connection is also supported with `asb.connect(endpoint=..., token=...)`.

Query methods return parsed JSON and raise `asb.ApiError` for HTTP failures.
The exception exposes `status` and `body`. A missing resource raises
`asb.ApiNotFound`, which also inherits from `KeyError`. Action methods return
`(http_status, body)`; callers should check the status before using the result.

### HTTP

Use the discovery file's `endpoint` with routes under `/v1`. Send
`Authorization: Bearer <token>` on authenticated requests and
`Content-Type: application/json` when sending a JSON body. `GET /v1/version`
is available without authentication. Send `{}` for POST or PUT operations
that have no options.

`GET /v1/operations` returns the operation catalogue, including each operation's
name, HTTP method, path, and input schema. Python exposes it through
`c.operations()` and can invoke an operation with
`c.operation(operation_name, **arguments)`.

For direct HTTP calls, find the entry in `operations` by `name`. Use its
`method` and prefix its `path` with `/v1`. Substitute path parameters such as
`{vm_id}` in the URL. Send only the remaining `inputSchema` arguments in the
JSON body.

### MCP

1. Open App Sandbox and select **MCP online** in the toolbar.
2. Choose **ChatGPT desktop**, **Codex CLI**, **Claude Code**, **GitHub Copilot in VS Code**
   or **Other MCP client**. Follow the instructions for your client on this computer.
3. Start a new session and ask for a read-only check.

> Use the App Sandbox vm_list tool to list my VMs and their current states. Make no changes.

For manual setup, choose **Streamable HTTP**. Use `mcpEndpoint` from
`host.json` as the URL and send `Authorization: Bearer <token>` with the
current token. The endpoint is `/mcp` on the API listener. A remote connector
cannot reach this computer's loopback address directly.

The token changes each time App Sandbox restarts. Rerun the launch command
shown in the app or update the client's header. If the port changed, update
the URL too.

### Run a test across VMs

Give each worker a different VM. Your AI client manages the workers and
chooses which tools they can use. One worker can operate a guest while you
use another.

1. Call `api_version` for host capabilities and `vm_list` for persistent IDs.
   Use each entry's `id` as `vm_id`. Use `template_list` for template IDs.
2. Start stopped guests with `vm_start`. Follow [status events](#status-events)
   or check `vm_status` until each guest is online. Open [Swarm Manager](#swarm-manager)
   if you want to watch.
3. [Transfer the build](#file-transfers) and check completion. Use
   [SSH](#streaming-ssh-sessions) for command output and `screenshot` for
   the actual desktop. Neither takes control of the guest's input.
4. For UI tests, [request control](#desktop-input-and-user-control) of that
   VM, then send `input` actions. Check the result with a fresh screenshot.
   Finish with `input_finish` and close any SSH sessions.

### MCP tools

Use `tools/list` to discover the tools and argument schemas on the connected
version. Each API operation has a matching MCP tool. The three event tools
manage subscriptions within an MCP session.

For example, to read a VM's status, replace the sample ID with an `id` from
`vm_list`. HTTP uses `GET /v1/vm-ids/vm-0123456789abcdef`. MCP takes the ID
in `arguments` alongside any other tool options.

```json
{
  "jsonrpc": "2.0",
  "id": 2,
  "method": "tools/call",
  "params": {
    "name": "vm_status",
    "arguments": {"vm_id": "vm-0123456789abcdef"}
  }
}
```

<details>
<summary>Implementing a Streamable HTTP client</summary>

1. POST a JSON-RPC 2.0 `initialize` request to `/mcp` with a request ID and
   no session header. Supported protocol versions are `2025-03-26`,
   `2025-06-18` and `2025-11-25`.
2. On subsequent requests, send the returned `Mcp-Session-Id` header and
   the negotiated `MCP-Protocol-Version`. Keep sending the bearer token.
   If you send `Origin`, use `http://127.0.0.1:<port>` or `http://localhost:<port>`
   with the server's port.
3. POST `notifications/initialized` without an ID. Expect HTTP `202`.
   Send `tools/list` and `tools/call` as POST requests with IDs.
4. Use `DELETE /mcp` to end the session. If the session returns HTTP `404`,
   initialize again and renew any event subscription. `GET /mcp` returns
   `405`. For HTTP event streaming, use [`GET /v1/events`](#status-events).

</details>

| Tool group | Tools |
|---|---|
| Discovery | `api_version`, `host_status`, `vm_list` |
| Swarm Manager | `host_monitors`, `grid_open`, `grid_fullscreen`, `grid_status`, `grid_configure`, `grid_close` |
| VMs | `vm_status`, `vm_create`, `vm_edit`, `vm_start`, `vm_shutdown`, `vm_stop`, `vm_delete` |
| Templates | `template_list`, `template_status`, `template_create`, `template_delete` |
| Viewer | `display_status`, `display_configure`, `display_open`, `display_close`, `send_sas` |
| Files | `file_list`, `file_transfer_start`, `file_transfer_batch`, `file_transfer_list`, `file_transfer_status`, `file_transfer_cancel` |
| Screenshots | `screenshot` |
| Desktop input | `input_status`, `input_request_control`, `input_wait_for_control`, `input`, `input_finish` |
| SSH | `ssh_info`, `ssh_open`, `ssh_list`, `ssh_read`, `ssh_write`, `ssh_close` |
| Snapshots | `snapshot_list`, `snapshot_take`, `snapshot_delete`, `snapshot_rename`, `snapshot_delete_branch` |
| Events | `events_subscribe`, `events_read`, `events_unsubscribe` |
| Host | `host_shutdown` |

**Check the tool result even on HTTP `200`.** A JSON-RPC failure has a
top-level `error`. A failed tool call sets `result.isError` to `true` and
puts the API error in `result.structuredContent.error`. Read its `code` and
`message` before deciding whether to retry.

On success, read `result.structuredContent`. Screenshots put metadata there
and the PNG in an image block in `result.content`. SSH reads include readable
output in text blocks and the original base64 bytes in `structuredContent`.

### Port configuration

The default shared API/MCP port is `51152`. To select a port, edit `ApiPort` in
the existing `[Settings]` section of `vms.cfg`, next to `host.json`, while
AppSandbox is closed:

```ini
[Settings]
ApiPort=51152
```

The value must be an integer from `1` to `65535`. It is read at startup. If the
port is occupied, AppSandbox increments it by one until it finds an available
port or reaches `65535`. The selected port stays fixed for that run. The API
and MCP URLs are printed in the application log and written to `host.json`.

### Platform support

`version()["capabilities"]` advertises `snapshots`, `templates`, `screenshots`,
`input`, `sshSessions`, `gpuSelection`, `diskResize`, `fileTransfers`, `guestOs`,
`templateGuestOs`, and `networkModes`. `guestOsNames` maps the guest identifiers to display labels.
On Mac, `metalGpuMemory` also indicates whether the host offers App Sandbox
Metal GPU memory configuration. Check capabilities before choosing an
operation or guest type. A tool can be listed on an unsupported host.

| Feature | Windows host | macOS host |
|---|---|---|
| Guest operating systems | Windows 11, Ubuntu 26.04 LTS | Windows 11, Ubuntu 26.04 LTS, macOS 27 |
| Templates | Windows guests | Windows and macOS guests |
| Snapshots and branches | Supported | Unsupported |
| Screenshots and desktop input | Supported | Supported |
| Streaming SSH and SSH-key deployment | Supported | Supported |
| Open/close VM viewer | Supported | Supported |
| GPU selection by `gpuId` | Host GPU | App Sandbox Metal GPU for Windows and Ubuntu when available |
| File and folder transfers | Supported | Supported |
| Network modes | `0` None, `1` NAT, `2` External, `3` Internal | `1` NAT |

The OS identifiers are `windows11`, `ubuntu2604lts`, and `macos27`, selecting
Windows 11, Ubuntu 26.04 LTS, and macOS 27 respectively. No other Linux distribution
or Ubuntu version is supported. Use `osName` and `guestOsNames` for display labels.

Windows and Ubuntu guests support [literal Unicode input and virtual gamepads](#input-actions)
with compatible guest components. Native macOS guests accept mapped physical
keys and text representable by the host keyboard layout.

Windows and Ubuntu guest screenshots require their AppSandbox guest display
components. Native macOS screenshots use the VM display. Screenshot capture,
SSH, and desktop input can be used with the viewer open or closed.

## VM identity and status

VM IDs have the form `vm-0123456789abcdef`; template IDs have the form
`template-0123456789abcdef`. VM and template operations use their respective
resource types. `list()` returns VMs, and `templates()` returns completed
templates. A template build is queried using its template ID.

Python VM methods accept a name or an explicit `vm_id=` keyword. Template
methods accept a name or `template_id=`. MCP operations use explicit `vm_id`
or `template_id` arguments. For example:

```python
vm_id = c.vm_id("dev")
print(c.status(vm_id=vm_id))
```

Names are case-insensitive, and ambiguous name lookups are rejected. Use IDs
when retaining a resource identity across calls.

`vm_list` returns a `vms` array. Pass a VM's `id` as `vm_id` to `vm_status`.
`template_list` returns a `templates` array of completed templates. To track
a build in progress, pass the `id` from `template_create` as `template_id`
to `template_status`.

Both hosts include these fields in each VM status object:

```text
id, name, osType, osName, diskDirectory, state, running, agentOnline,
installComplete, building, progress, sshState, sshPort, ramMb,
hddGb, cpuCores, gpuMode, networkMode, displayOpen, gpuId, gpuName,
diskResizeSupported, fileTransferSupported, agentVersion
```

Windows also returns `netAdapter`. macOS adds `gpuMemoryMb`,
`gpuAcceptedMemoryMb` and `gpuWorkerReady`. If the guest has not reported
an agent version, `agentVersion` is `"unknown"`.

Both hosts use the first matching condition to derive `state`:

| State | Meaning |
|---|---|
| `building` | Preparing the guest disk or installation |
| `booting` | VM start is in progress |
| `stopped` | Powered off |
| `stopping` | Running VM has a shutdown request in progress |
| `installing` | Powered on, with installation incomplete |
| `booting` | Installed guest is running and waiting for its agent |
| `online` | Installation complete and guest agent online |

The guest agent is the service installed inside the VM. Its version is
reported as `agentVersion`. Your AI client runs separately.

Use `running` to check whether the VM is powered on and `agentOnline` for guest
agent availability. `building` and `progress` report provisioning progress.
`displayOpen` reports viewer presence. Desktop input ownership is reported
separately by `input_status()`.

## Create and manage VMs

`create()` provisions and automatically starts a VM asynchronously. A `202`
response accepts the request; use status polling or events to follow its
progress. Installation time depends on the guest OS and host resources.

This example creates a Windows guest on a Windows host. Use an installer image
matching the guest architecture. Windows and Ubuntu guests on macOS require ARM64 images.

```python
code, created = c.create(
    name="dev",
    osType="windows11",
    imagePath=r"C:\ISOs\Windows.iso",
    ramMb=8192,
    cpuCores=4,
    networkMode=1,
    gpuMode=1,
    adminUser="user",
    adminPass="test123",
    sshEnabled=True,
    sshDeployKey=True,
)
if code != 202:
    raise RuntimeError(created)
vm_id = created["id"]
print(c.wait_online(vm_id=vm_id, timeout=2400))
```

For a native macOS VM, omit `imagePath`. AppSandbox automatically downloads the
macOS restore image from Apple and reuses its cache on subsequent installations.
Select a ready macOS template with `templateId` or `templateName` to clone it instead.

### Creation settings

Use these JSON fields with `vm_create` (`POST /v1/vms`) or `template_create`
(`POST /v1/templates`). Paths refer to the host running App Sandbox.
Supply `adminUser` and `adminPass` even though the discovery schema only
marks `name` and `osType` as required.

For a new Windows or Ubuntu VM, choose graphics by host:

- **Windows** — Set `gpuMode` to `1` for the default GPU or pass a `gpuId`
  from `host_status.gpus`. Omitting both selects `0` (no GPU sharing).
- **Mac** — Omit both fields to use Metal for guest types listed in the
  GPU's `defaultFor` array. To select Metal explicitly, pass
  `gpuId: "appsandbox-metal"`. Setting only `gpuMode: 1` skips automatic
  Metal selection.

| Key | Meaning |
|---|---|
| `name` | Required guest hostname. Letters, digits, and hyphens; not all digits; no leading/trailing hyphen. Windows names are at most 15 characters; Ubuntu/macOS names at most 63. Ubuntu names must be lowercase. Names must be unique across VMs and templates. |
| `osType` | Required. Choose a value from `capabilities.guestOs`, or `templateGuestOs` when creating a template. Use `windows11`, `ubuntu2604lts`, or `macos27` as advertised by the host. |
| `imagePath` | Host path to a Windows or Ubuntu 26.04 LTS installer ISO, required when creating from an image. Omit for `macos27` to automatically download and cache the macOS restore image. Omit when using a template. |
| `templateName` / `templateId` | Select one ready template matching the guest OS. `templateId` uses the `template-…` identity. Specify only one selector. |
| `diskDirectory` | Parent directory for the VM's storage; omitted or empty uses the host's `defaultDiskDirectory`. |
| `ramMb` | At least 4096 MB and an even integer. Omitted or zero uses half the host's RAM, with a 4096 MB floor and a 12288 MB cap. The cap applies only to the automatic default; explicit allocations can be larger. |
| `hddGb` | Ubuntu 26.04 LTS: at least 40 GB, default 40 GB. Windows/macOS: at least 64 GB, default 64 GB. Omitted or zero selects the default. Template clones default to the larger of the guest minimum and the template's disk capacity, and cannot be smaller than their template. |
| `cpuCores` | At least 1. Omitted or zero uses 4. |
| `gpuMode` | `0` None, `1` Default GPU mode. Acceleration depends on the host and guest platform. |
| `gpuId` | Select an ID from `host()["gpus"]`. On Mac, use `appsandbox-metal` when listed for a Windows or Ubuntu VM. Omit it for template builds and macOS guests. |
| `gpuMemoryMb` | App Sandbox Metal GPU memory budget in MiB. The minimum and default are 2048. Zero selects the default. Available memory also depends on VM RAM and other running VMs. |
| `networkMode` | Defaults to `1` NAT. Supported values are listed in `capabilities.networkModes`. |
| `netAdapter` | For External mode on Windows hosts, use a host adapter name or the `netAdapter` value of an existing switch from `host()`. |
| `adminUser` | Required guest account name. Ubuntu: at most 32 characters, starts with `[a-z_]`, then `[a-z0-9_-]`. Windows: at most 20 characters, subject to Windows account-name rules; for a VM, the account name must differ from its VM name. Native macOS: at most 63 UTF-8 bytes, no spaces or reserved names. |
| `adminPass` | Required, nonempty guest account password. Ubuntu: at least 6 characters and at most 255 UTF-8 bytes. Windows: at most 127 UTF-16 code units. Native macOS: at least 4 characters and at most 127 UTF-8 bytes. |
| `testMode` | Windows 11 guests only. Disable Secure Boot and enable Windows test-signing. |
| `sshEnabled` | Provision SSH and forward a loopback port. |
| `sshDeployKey` | Deploy the AppSandbox public key for passwordless SSH; requires `sshEnabled: true`. |
| `isTemplate` | Create a template through the VM creation route. `create_template()` provides a dedicated template creation method. Templates cannot be created from another template. |

Requests use JSON integers, booleans, and strings of the declared types. Unknown
fields, duplicate JSON keys, malformed JSON, invalid Unicode, NUL characters,
and oversized bodies are rejected. The JSON request-body limit is 65,535 bytes.
The SDK sends RAM values as supplied; use an even number of megabytes.

### Python methods

VM-specific methods below also accept `vm_id=...` in place of `name`.

| Method | Result or effect |
|---|---|
| `version()` | `{product, version, apiVersion, hostOs, capabilities}` |
| `host()` | Host capacity, VM resource totals, `defaultDiskDirectory`, and `gpus` |
| `list()` | VM status objects |
| `vm_id(name)` | Resolve a name to its persistent VM ID |
| `status(name)` | One VM status object |
| `create(**cfg)` | `(status, body)`; create and auto-start a VM |
| `edit(name, **fields)` | `(status, body)`; edit a stopped VM |
| `start(name, snap_index=-1, branch_index=-1, branch_name=None, open_display=None)` | `(status, body)`; start from the current disk or a supported snapshot/branch |
| `shutdown(name)` | `(status, body)`; request graceful shutdown |
| `stop(name)` | `(status, body)`; force power-off |
| `delete_vm(name)` | `(status, body)`; delete a VM and its storage |
| `wait(name, target_states, timeout=300, interval=2)` | Poll until `state` matches a string or set of states; raise `TimeoutError` on expiry |
| `wait_online(name, timeout=900)` | Wait for `online` |
| `shutdown_daemon(force=False)` | `(status, body)`; stop AppSandbox; active VMs prevent shutdown unless forced |

`host()` returns `hostCores`, `hostRamMb`, `freeGb`, `vmCores`, `vmRamMb`,
`vmHddGb`, `defaultDiskDirectory`, and `gpus`. GPU entries contain `id` and
`name`. Windows also reports `location`. On Mac, the Metal entry includes
`minMemoryMb`, `maxMemoryMb`, `defaultMemoryMb` and `defaultFor`. When creating
a VM, omit both `gpuMode` and `gpuId` to use Metal for guest types listed in
`defaultFor`. Windows template builds on Mac use software graphics. Choose
Metal when deploying the VM from the template. Check `gpuWorkerReady`
and `gpuAcceptedMemoryMb` in the running VM's status to verify activation.

`edit()` accepts `ramMb`, `cpuCores`, `gpuMode`, `gpuId`, `networkMode`,
and platform-specific `gpuMemoryMb` or `netAdapter`. Use `hddGb` to
permanently grow the disk on a VM with a compatible guest agent and no
snapshots or branches. The system volume expands on the next boot.
The VM must be stopped and its configuration unlocked. Names are fixed at
creation. Query failures raise exceptions; action failures are returned in
the `(status, body)` result.

## Templates, snapshots, and branches

| Python method | Result or effect |
|---|---|
| `templates()` | Completed templates with `id`, `name`, `osType`, `osName`, `hddGb`, `ready`, `state`, `building`, and `progress` |
| `template(name)` / `template(template_id=...)` | Template status, including a build in progress |
| `create_template(**cfg)` | `(status, body)`; create a template using creation settings |
| `delete_template(name)` / `delete_template(template_id=...)` | `(status, body)`; delete a template or cancel its build where supported |
| `snapshots(name)` | Snapshot list, including branch information |
| `snapshots_full(name)` | Snapshots, `baseBranches`, and `current: {snapIndex, branchIndex}` |
| `snap_take(name, snapname=None)` | `(status, body)`; take a snapshot while stopped |
| `snap_rename(name, index, new_name, branch_index=-1)` | `(status, body)`; rename a snapshot or a selected branch |
| `snap_delete(name, index)` | `(status, body)`; delete a snapshot |
| `snap_delete_branch(name, index, branch_index)` | `(status, body)`; delete a branch |

Templates support Windows guests on both hosts and macOS guests on macOS hosts.
Snapshots and branches require a Windows host. Template deletion can be refused
while a VM or active copy depends on it.

On macOS hosts, deletion is refused while the disk installer or template-copy
phase is active. Wait for that phase to finish before deleting the resource.

Create a branch by starting from a snapshot with a branch name:

```python
c.start("dev", snap_index=2, branch_name="experiment", open_display=False)
```

For `vm_start` or HTTP `POST /v1/vm-ids/{vm_id}/start`, use `snapIndex`
with either `branchName` to create a branch or `branchIndex` to select one.
Omit all three to boot the current disk. Use `snapIndex: -2` for the base
disk. The snapshot tools use `snapshot_index` for the path index.
`snapshot_rename` takes `name` and an optional `branchIndex`.
`snapshot_delete_branch` takes `branch_index`.

Use `snap_index=-2` for branches of the base disk. The base disk itself is not
a deletable snapshot; its branches can be renamed or deleted. Snapshot and
branch indices must be integers within the operation's supported range.

## Swarm Manager

Swarm Manager shows every running VM, including those started with
`openDisplay: false`. Opening it brings standalone viewers into one workspace.
Closing it returns to List and leaves the guests running. The workspace
requires the desktop app on Windows or macOS. A headless host returns
`501 not_supported` for these tools.

| MCP tool | Arguments and result |
|---|---|
| `host_monitors` | Read `monitors`. Each entry has `id`, `name`, `primary`, desktop bounds (`x`, `y`, `width`, `height`) and `gridFullscreen`. Coordinates increase right and down from the primary display. |
| `grid_open` | Open a regular window or leave fullscreen. |
| `grid_fullscreen` | Pass `monitorId` from `host_monitors`. Omit `expandedVmId` or use `"all"` to show every VM. Pass a running VM ID to enlarge it. |
| `grid_status` | Read `active`, layout and ordered `panes`. In List this returns `{"active":false}`. |
| `grid_configure` | Change one or more settings in an active workspace. |
| `grid_close` | Return to List without stopping VMs. |

For example, ask your agent to put Swarm Manager fullscreen on the monitor
to the right, give the Windows VM 60% of the width and stack the others
beside it. The agent can match the monitor by position, call `grid_fullscreen`
with its ID, then call `grid_configure` with the Windows VM first. Replace
the example ID with the actual running VM's ID.

```json
{"layout":"left","mainPercent":60,"order":["vm-0123456789abcdef"],"expandedVmId":"all"}
```

- `layout` accepts `auto`, `grid`, `columns`, `stack`, `left`, `right`, `top` or `bottom`.
  The last four place the first VM on that side. Set `mainPercent` from 30 to 75 in steps of 5.
- `order` accepts up to 32 unique running VM IDs. Omitted VMs follow.
  Use `[]` for library order. `expandedVmId` selects one VM or `"all"`.
- `reset: true` restores defaults before applying other settings.

Changes are asynchronous. After acceptance, check `grid_status` for the
requested state and `host_monitors` for fullscreen placement. If you receive
a conflict during a transition, check the state before retrying.
Pane bounds (`left`, `top`, `right`, `bottom`) are in the host window. For
guest input, use pixels from that VM's screenshot.

Python uses the same operation names and argument keys as MCP.

```python
print(c.operation("host_monitors"))
print(c.operation("grid_status"))
```

## File transfers

Check `fileTransferSupported` in `vm_status` before copying.
Use these tools to copy builds into a guest or collect test artifacts without
guest networking, SSH or clipboard sharing. They require a compatible guest
agent. File contents travel directly between the host and guest.

| MCP tool | Arguments in addition to `vm_id` |
|---|---|
| `file_list` | Set `side` to `host` or `guest`. Omit `path` for the home directory. Pass `nextOffset` as `offset` for the next page. The maximum `limit` is 512. |
| `file_transfer_start` | Set `direction` to `toGuest` or `fromGuest`, `mode` to `file` or `directory`, and `hostPath` and `guestPath` to the exact paths including the destination name. |
| `file_transfer_batch` | Use the same direction and two directory paths. Pass `items` with up to 128 immediate children, each with a `name` and `mode`. |
| `file_transfer_list` | List recent transfers for the VM. |
| `file_transfer_status` | Pass the returned `transferId` as `transfer_id`. Batch results have a separate ID for each entry in `transfers`. |
| `file_transfer_cancel` | Pass `transfer_id`, then check status until the job ends. |

`file_list` returns `path`, `entries`, `totalEntries` and `nextOffset`.
Stop paging when `nextOffset` is null.

1. A successful start or batch request returns HTTP `202`. A single copy
   returns a job with a `transferId`. A batch returns a `transfers` array
   with one job per item. Each VM runs one copy at a time.
2. Poll `file_transfer_status` with the same `vm_id` and each `transfer_id`.
   States `queued`, `running` and `cancelling` are still pending. Progress
   includes `bytesTransferred`, `bytesTotal` (null until known),
   `filesCompleted` and `bytesPerSecond`.
3. Only `completed` means the copy succeeded. On `failed` or `cancelled`,
   inspect the job's `errorName`, `errorCode` and `error` even if the status
   request returned HTTP `200`.

Existing destinations are never overwritten. For `symbolic_links_present`,
ask whether to omit links or cancel. Retry with `skipSymbolicLinks: true`
only if the user chooses to omit them.

The Python methods have the same names. Use `host_path`, `guest_path` and
`skip_symbolic_links` for their keyword arguments.

## Viewers and screenshots

| Python method | Result or effect |
|---|---|
| `display_status(name)` | Read viewer and guest display settings without opening a viewer |
| `configure_display(name, fullscreen=..., hdr_enabled=..., automatically_disable_extra_displays=...)` | Set one or more supported options |
| `send_sas(name)` | Request Ctrl+Alt+Del in a supported Windows guest |
| `display_ready(name)` | Whether the display is ready to open |
| `open_display(name)` | `(status, body)`; open or focus the local viewer |
| `close_display(name)` | `(status, body)`; close the local viewer |
| `screenshot(name, timeout_ms=5000)` | `(status, body)`; capture a native-resolution PNG |

All methods accept `vm_id=...`. The viewer is a window on the host showing
the VM's graphical desktop. The guest desktop continues running when that
window is closed. Opening the window requires a ready guest display and a
host session that can show windows. If AppSandbox itself runs in a
non-interactive session, `open_display` returns `409 no_display`.

Use `start(name, open_display=False)` in Python or `openDisplay: false` with
`vm_start` to skip the standalone viewer. Closing a viewer leaves the VM
and its input task running. In Swarm Manager, `display_open` brings the
VM into view and `display_close` leaves the pane open. Use `grid_close` to
leave the workspace.

Read `display_status` before sending changes and again to confirm them.
`display_open` can return `202` with `displayOpen: false` while the pane
opens. Check `display_status.open` before configuring fullscreen.

- `open` and `ready` describe viewer presence and display readiness.
  To change `fullscreen` on an open standalone viewer, call `display_configure`.
  Use `grid_fullscreen` for Swarm Manager.
- `hdrEnabled` and `automaticallyDisableExtraDisplays` are null until a
  guest reports support. Set only options reported as booleans. Send HDR
  and the saved extra-display setting in separate requests. HDR control is
  available on supported Windows and Ubuntu guests.
- Call `send_sas` only when `sasSupported` is true. Verify the Windows
  security screen with a screenshot after the request is accepted.

Screenshots work with the viewer open or closed and do not claim desktop
input. HTTP and MCP accept `timeoutMs` from 1 through 10000 (default 5000).
The HTTP response is a JSON object with two fields:

```text
metadata: vmId, vm, osType, osName, width, height, stride, frameSeq,
          gpuSharingActive, elapsedMs
image:    mimeType, data
```

`image.mimeType` is `image/png` and `image.data` is base64-encoded PNG data.
MCP presents the PNG as image content and the metadata as structured content.
The API returns images in memory; a client can save one explicitly:

```python
import base64
from pathlib import Path

code, capture = c.screenshot("dev")
if code != 200:
    raise RuntimeError(capture)
Path("desktop.png").write_bytes(base64.b64decode(capture["image"]["data"]))
```

`timeout_ms` accepts `1` through `10000`. Display changes can temporarily
prevent capture; callers may retry a failed screenshot.

## Desktop input and user control

Each VM has its own human/agent input session. Assign one worker per VM.
Only one side can send desktop input at a time. The agent supplies
its `identity`, model `vendor`, `model`, and task `purpose` when requesting
control. Use `unknown` when vendor or model information is unavailable.
Identity, vendor, and model are limited to 80 characters each; purpose is
limited to 300. Each must be nonempty.

| Python method | Result or effect |
|---|---|
| `input_status(name)` | Current ownership, task state, agent details, cursor, and viewer presence |
| `input_request_control(name, identity=..., vendor=..., model=..., purpose=...)` | `(status, body)`; begin desktop work |
| `input_wait_for_control(name, timeout_ms=30000)` | `(status, body)`; wait for control or task completion without forcing takeover |
| `input(name, actions=[...])` | `(status, body)`; send a batch of actions |
| `input_finish(name)` | `(status, body)`; finish work or acknowledge cancellation, release input, and hide its overlay |

All methods accept `vm_id=...`. Check `agent_has_control` before sending input.
While an agent works, the viewer displays its identity, vendor, model, purpose,
and cursor. The viewer's mouse controls let the user:

- **Take control:** pause agent input and use the guest directly.
- **Return control:** resume the unfinished agent task.
- **Stop agent:** cancel the task.

On `409 user_has_control`, stop sending input and wait with
`input_wait_for_control`; the user must choose Return control. The HTTP and
MCP field is `timeoutMs` (1–60000, default 30000). A wait can expire without
returning control, so inspect the flags. On `410 agent_cancelled`, acknowledge
with `input_finish` and end the task. Start another task only on a new user
instruction. Call `input_finish` when work finishes or is abandoned.

Input status includes `state` (`agent`, `user`, or `available`), `vmId`, `vm`,
`generation`, `work_id`, `agent_has_control`, `agent_waiting_for_control`,
`user_has_control`, `agent_finished`, `agent_cancelled`, `revoked`,
`viewer_open`, and `viewer_focused`. Active task details include `identity`,
`vendor`, `model`, and `purpose`. `cursor` is null when unknown; otherwise it
contains `xNormalized`, `yNormalized`, and `range: 65535`.

### Input actions

Each request contains `actions`, a nonempty array of at most 128 actions.
Send coordinates in the native screenshot's pixel space, supplying its
`width` and `height` with each move or click. Buttons are `0` left, `1` right,
and `2` middle. Keys use PC set-1 scan codes; `down` defaults to true and
`extended` defaults to false.

| Action | Fields |
|---|---|
| `move` | `x`, `y`, `width`, `height` |
| `click` | `x`, `y`, `width`, `height`, optional `button`; sends a press and release |
| `button` | `button`, `down`; sends a button press or release at the current position |
| `scroll` | `delta`, from `-12000` through `12000` |
| `key` | `scan` from `1` through `255`, `down`, `extended` |
| `text` | `text`; types physical keys using the host keyboard layout |
| `unicode` | `text` containing literal characters for Windows or Ubuntu |
| `gamepad` | Full controller state for a slot on Windows or Ubuntu |

Use `key` for shortcuts and `text` to type through the host keyboard layout.
Use `unicode` for literal text such as `東京 café` regardless of layout.
Focus a text field first. Ubuntu requires a compatible GNOME session after
login. Older Windows guest components can ignore Unicode even when dispatch
succeeds. Verify the resulting text. Native macOS guests accept mapped keys
and layout-representable `text` only.

For example, after acquiring control and focusing the input field, pass
this action in the `input` tool's `actions` array.

```json
{"type":"unicode","text":"東京 café"}
```

Coordinates must fall within the supplied dimensions, which support widths
from `2` through `7680` and heights from `2` through `4320`. A batch supports
at most 4096 text characters across its `text` and `unicode` actions.

For example, after acquiring control, this batch presses and releases Enter:

```python
code, result = c.input("dev", actions=[
    {"type": "key", "scan": 28, "down": True},
    {"type": "key", "scan": 28, "down": False},
])
```

Successful input returns `handledActions`, `acknowledgement`, and `control`.
The acknowledgement is `injector_processed` for the guest input-helper path
or `virtual_device_dispatched` for native macOS. It reports input dispatch,
not completion of the guest application's response; inspect a screenshot or
the guest's output to verify the result.

### Virtual gamepads

On supported Windows and Ubuntu guests, each `gamepad` action replaces the
entire state of one slot. Omitted buttons and axes return to neutral.
A slot defaults to 0 and accepts 0–3. Set `connected` to false with no
active inputs to unplug it.

| Fields | Values |
|---|---|
| `buttons` | Unique entries from `a`, `b`, `x`, `y`, `up`, `down`, `left`, `right`, `lb`, `rb`, `ls`, `rs`, `menu`, `view`, `guide`, `share` |
| `lx`, `ly`, `rx`, `ry` | Stick axes from −32768 to 32767. Positive Y is up. |
| `lt`, `rt` | Triggers from 0 to 1023 |

To test a controller prompt, send `{"type":"gamepad","slot":0}` in
`actions`. Acknowledgement can precede device startup. Check
`input_status` for `gamepads[0].active` and `gamepadError`. Once active,
send a state with `"buttons":["a"]`, then a neutral state to release it.
Use `motorSequence`, `low`, `high`, `leftTrigger`, `rightTrigger` and
`durationMs` on the slot to inspect rumble feedback.

## SSH and key deployment

Create VMs with `sshEnabled=True` and `sshDeployKey=True` to provision SSH and
deploy the AppSandbox public key. Key deployment requires SSH to be enabled.
The keypair is stored under `ssh/` next to the discovery file; `asb.key_path()`
returns the private key path.

`ssh_info(name)` returns `host`, `port`, `user`, `sshState`, `enabled`, and
`keyDeployed`. SSH state values are `0` inactive, `1` installing, `2` ready,
`3` failed, and `4` ready with the key deployed. The loopback-forwarded
connection does not require guest networking.

A regular SSH client can use these details:

```python
import subprocess

info = c.ssh_info("dev")
subprocess.run([
    "ssh", "-i", asb.key_path(), "-p", str(info["port"]),
    "%s@%s" % (info["user"], info["host"]), "hostname",
], check=True)
```

### Streaming SSH sessions

MCP, HTTP, and Python can open host-owned SSH sessions with independent stdin,
stdout, and stderr. Sessions do not claim desktop input or activate its overlay.
The host needs its system OpenSSH client and the AppSandbox key deployed in
the guest. Close each session when finished.

Pass the `sshSessionId` from `ssh_open` as `ssh_session_id` for subsequent
calls with the same `vm_id`. For HTTP, put both IDs in the URL. To set a read
timeout, POST to the session's `/read` route with `timeoutMs` (default 1000).
If `ssh_open` returns `ssh_session_limit_reached`, drain finished sessions or
close unused ones before opening another.

When all slots are in use, `ssh_open` first tries to reclaim the longest idle
session whose command has exited and that had no `ssh_read` or `ssh_write` for
5 minutes. Its unread output is discarded; later reads and writes return
`ssh_session_reclaimed` (410). Sessions that are still running are never
reclaimed, so close the ones you no longer need.

`ssh_list` (`GET /v1/ssh/sessions`) shows the open sessions of all VMs, so a
client can find sessions it forgot to close. Each entry has `running`,
`idleSeconds` since the last open, read or write, and the start of `command`.
A high `idleSeconds` does not mean that a running command is done. Close a
running session only if you opened it and its work is done.

| Python method | Result |
|---|---|
| `ssh_open(name, command="", pty=False)` | `(status, body)` with `vmId`, `sshSessionId`, `closed: false` |
| `ssh_list()` | `limit` and `sessions` with IDs, `running`, `idleSeconds`, `command` |
| `ssh_read(name, ssh_session_id, timeout_ms=1000)` | `(status, body)` with IDs, `running`, `exitCode`, `stdinError`, `stdoutBase64`, `stderrBase64` |
| `ssh_write(name, ssh_session_id, data="", close_stdin=False)` | `(status, body)` with IDs, `queuedBytes`, and `stdinClosing` |
| `ssh_close(name, ssh_session_id)` | `(status, body)` with IDs and `closed: true` |

All methods accept `vm_id=...`. `ssh_read` accepts waits from `0` through
`10000` milliseconds. Empty output with `running: true` means the command is
still working. Read until `running` is false and both streams are empty.
The host reclaims drained sessions. Use `ssh_close` for cleanup even if
you exit early.

For interactive programs such as PowerShell, pass `pty: true` to `ssh_open`
(`pty=True` in Python). Send a carriage return (`\r`) for Enter. Terminal mode
can echo input, include escape sequences and merge stdout and stderr.
Exit the shell before closing. For a command that needs no input, leave
`pty` off and close stdin immediately after opening the session.

`ssh_write` accepts Python `str` as UTF-8 text or `bytes` as binary stdin.
HTTP/MCP use either `stdin` or `stdinBase64`, never both. `closeStdin: true`
closes stdin after queued data is written. An empty write alone sends no
data; use `close_stdin=True` to signal EOF without additional input:

```python
c.ssh_write("dev", ssh_session_id, data=b"", close_stdin=True)
```

Writes are queued asynchronously; inspect `stdinError` in read results for
stdin delivery failures. Keep requests within the JSON body limit and split
large input into chunks. The host supports up to 16 SSH sessions, with bounded
input queues and up to 65,536 output bytes per stream in each read.

This example runs `hostname` on a running VM and reads its output:

```python
import base64
import sys

code, opened = c.ssh_open("dev", command="hostname")
if code != 200:
    raise RuntimeError(opened)
session_id = opened["sshSessionId"]
try:
    code, result = c.ssh_write("dev", session_id, close_stdin=True)
    if code != 200:
        raise RuntimeError(result)
    while True:
        code, output = c.ssh_read("dev", session_id)
        if code != 200:
            raise RuntimeError(output)
        stdout = base64.b64decode(output["stdoutBase64"])
        stderr = base64.b64decode(output["stderrBase64"])
        sys.stdout.buffer.write(stdout)
        sys.stderr.buffer.write(stderr)
        if not output["running"] and not stdout and not stderr:
            print("Exit code:", output["exitCode"])
            break
finally:
    c.ssh_close("dev", session_id)
```

## Status events

HTTP exposes Server-Sent Events at `/v1/events`. Python's `events()` yields
parsed dictionaries and blocks while waiting; iterate it in a background
thread when the rest of the client must continue working.

Event names include `vmListChanged`, `vmStateChanged`, `vmProgress`,
`templateStateChanged`, `templateProgress`, and `alert`. State and progress
events carry the VM or template ID. `vmListChanged` signals that lists should
be refreshed; `alert` carries a message. For example:

```json
{"event": "vmStateChanged", "id": "vm-0123456789abcdef", "name": "dev", "running": true}
```

For MCP, keep the same session throughout:

1. Call `events_subscribe` before starting work. The subscription starts at
   the current event cursor. Read current status for an initial snapshot.
2. Call `events_read` with `timeoutMs` (0–30000, default 1000) and
   `maxEvents` (1–64, default 64). Use `timeoutMs: 0` to poll without waiting.
   Only one read can be pending per session.
3. Process `events` and check `pendingEvents` and `droppedEvents`. The
   response also reports `subscribed`, `connected`, `streamEnded` and
   `streamError`. Call `events_unsubscribe` when finished.

Events have no replay guarantee. Refresh current VM or template status after
reconnecting, dropped events, or stream end. Use `status()`/`wait()` for
lifecycle control and `input_status()` for desktop input ownership.

## HTTP routes

Paths below are relative to `/v1`. VM subroutes also accept `/vms/{name}` in
place of `/vm-ids/{vm_id}`. Template resources accept `/templates/{name}` in
place of `/template-ids/{template_id}`.

| Method | Path | Operation |
|---|---|---|
| GET | `/version`, `/host`, `/operations` | Version/capabilities, host capacity, operation catalogue |
| GET | `/host/monitors` | List host monitors and fullscreen placement |
| POST | `/host/grid/window` | Open windowed Swarm Manager |
| GET, POST, PUT, DELETE | `/host/grid` | Read Swarm Manager state, open fullscreen, configure or close |
| GET | `/vms` | List VMs |
| POST | `/vms` | Create VM |
| GET, PUT | `/vm-ids/{vm_id}` | VM status or edit |
| POST | `/vm-ids/{vm_id}/start` | Start; optional snapshot/branch and `openDisplay` settings |
| POST | `/vm-ids/{vm_id}/shutdown` | Graceful shutdown |
| POST | `/vm-ids/{vm_id}/stop` | Force-stop |
| POST | `/vm-ids/{vm_id}/delete` | Delete VM |
| GET, POST | `/templates` | List completed templates or create one |
| GET, DELETE | `/template-ids/{template_id}` | Read/delete a template, or cancel a build where supported |
| GET, POST, PUT, DELETE | `/vm-ids/{vm_id}/display` | Read viewer status, open/focus, configure, or close |
| POST | `/vm-ids/{vm_id}/sas` | Request Ctrl+Alt+Del in a supported Windows guest |
| POST | `/vm-ids/{vm_id}/files/list` | Browse the host or guest |
| GET, POST | `/vm-ids/{vm_id}/files/transfers` | List transfers or queue a file or directory copy |
| POST | `/vm-ids/{vm_id}/files/transfers/batch` | Queue multiple files and directories |
| GET, DELETE | `/vm-ids/{vm_id}/files/transfers/{transfer_id}` | Check progress or request cancellation |
| POST | `/vm-ids/{vm_id}/screenshot` | JSON with metadata and a base64 PNG, optional `timeoutMs` |
| GET, POST | `/vm-ids/{vm_id}/input` | Input status or an `actions` batch |
| POST, DELETE | `/vm-ids/{vm_id}/input/control` | Request control or finish work |
| POST | `/vm-ids/{vm_id}/input/wait` | Wait for control; optional `timeoutMs` |
| GET | `/vm-ids/{vm_id}/sshInfo` | SSH connection details |
| POST | `/vm-ids/{vm_id}/ssh/sessions` | Open SSH session with optional `command` and `pty` |
| POST | `/vm-ids/{vm_id}/ssh/sessions/{ssh_session_id}/read` | Read stdout/stderr and exit state; optional `timeoutMs` |
| GET, POST, DELETE | `/vm-ids/{vm_id}/ssh/sessions/{ssh_session_id}` | Read, write stdin, or close session |
| GET, POST | `/vm-ids/{vm_id}/snapshots` | List or take snapshots |
| PUT, DELETE | `/vm-ids/{vm_id}/snapshots/{snapshot_index}` | Rename or delete snapshot |
| DELETE | `/vm-ids/{vm_id}/snapshots/{snapshot_index}/branches/{branch_index}` | Delete a branch |
| GET | `/events` | SSE event stream |
| POST | `/shutdown` | Stop AppSandbox; optional `force` |

## HTTP status and errors

HTTP `202` means the host accepted a request. Check the resulting state
before depending on it. MCP returns the operation's data in
`result.structuredContent`.

| Accepted operation | Response | How to confirm |
|---|---|---|
| VM creation, start, shutdown, stop or deletion | `ok`, `accepted`, `action`, `id`, `name` | `vm_status` or `vm_list` |
| Template creation or deletion | Same fields with a template ID | `template_status` or `template_list` |
| Snapshot or branch changes on Windows | Same fields with the VM ID | `snapshot_list` |
| Swarm Manager changes | `accepted: true` | `grid_status` and `host_monitors` |
| File transfer start or batch | One job or a `transfers` array | `file_transfer_status` for each job |
| Display configuration or pending viewer open | `ok`, `accepted` | `display_status` |
| Ctrl+Alt+Del | `ok`, `accepted` | `screenshot` |

Successful status queries, VM edits, screenshots, input and SSH calls use
HTTP `200`. A successful `host_shutdown` returns `200` with `stopping: true`.

Errors use this shape:

```json
{"error": {"code": "invalid_arg", "message": "Invalid operation arguments or guest response."}}
```

| Status | Meaning |
|---|---|
| `200` | Successful query or synchronous operation |
| `202` | Request accepted for processing |
| `400` | Invalid arguments, JSON, field types, indices, or request size |
| `401` | Missing or invalid bearer token |
| `403` | Guest permission denied (`permission_denied`), file access denied (`file_transfer_failed`) or invalid MCP origin (`invalid_origin`) |
| `404` | Resource, route, or session not found |
| `405` | Unsupported HTTP method for the route |
| `409` | Conflict or unavailable operation. Examples include `vm_running`, `vm_starting`, `vm_building`, `vms_active`, `no_display`, `display_not_ready`, `not_ready`, `user_has_control` and `file_transfer_agent_unsupported`. Unsupported display settings and Ctrl+Alt+Del can return `409 not_supported`. |
| `410` | Agent work cancelled by the user (`agent_cancelled`) |
| `500` | Operation failed (`operation_failed`, `automation_failed`, or an operation-specific code) |
| `501` | Unsupported host/guest feature, key, or layout text (`not_supported`) |
| `503` | Service busy or unavailable |
| `504` | Operation timed out (`timeout`) |

## Examples and product tests

Runnable Python scripts are in [`examples/`](examples/):

| Script | Purpose |
|---|---|
| `list_vms.py` | Read host information, VMs, and templates |
| `start_vm.py` | Start a VM and wait for it to be online |
| `stop_vm.py` | Graceful or forced VM shutdown |
| `full_lifecycle.py` | Create, wait, edit, snapshot, branch, and delete |
| `stream_events.py` | Read SSE events |
| `admin.py` | Host and template administration |

The product test suite and its setup instructions are in [`tests/`](tests/).
It creates disposable VMs and needs the corresponding installation images.
