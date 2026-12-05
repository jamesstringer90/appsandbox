#include "api_operations.h"

#define STR "{\"type\":\"string\"}"
#define INT "{\"type\":\"integer\"}"
#define ASB_STRING_VALUE(x) #x
#define ASB_STRING(x) ASB_STRING_VALUE(x)
#define BOOL "{\"type\":\"boolean\"}"
#define OS_TYPE "{\"type\":\"string\",\"description\":\"windows11, ubuntu2604lts, or macos27. These identify Windows 11, Ubuntu 26.04 LTS, and macOS 27. Other Linux distributions and versions are unsupported.\"}"
#define IMAGE "{\"type\":\"string\",\"description\":\"Host path to a Windows or Ubuntu installer ISO. Omit for macos27: AppSandbox automatically downloads and caches the macOS restore image. Omit when using a template.\"}"
#define NET_ADAPTER "{\"type\":\"string\",\"description\":\"Windows External networking adapter name or the netAdapter value of an existing switch from host_status. Use an empty string for automatic adapter selection.\"}"
#define RAM "{\"type\":\"integer\",\"minimum\":0,\"description\":\"Even MB, at least 4096. Omitted or zero uses half host RAM, capped at 12288 MB with a 4096 MB floor. Explicit allocations may exceed the default cap.\"}"
#define DISK "{\"type\":\"integer\",\"minimum\":0,\"description\":\"Ubuntu 26.04 LTS: minimum and default 40 GB. Windows/macOS: minimum and default 64 GB. Omitted or zero uses the default or the larger template disk size.\"}"
#define VM "\"vm_id\":{\"type\":\"string\",\"pattern\":\"^vm-[0-9a-f]{16}$\"}"
#define TEMPLATE "\"template_id\":{\"type\":\"string\",\"pattern\":\"^template-[0-9a-f]{16}$\"}"
#define TRANSFER "\"transfer_id\":{\"type\":\"string\",\"pattern\":\"^ft-[0-9a-f]{16}$\"}"
#define OP(name,description,method,path,properties,required) \
    "{\"name\":\"" name "\",\"description\":\"" description "\",\"method\":\"" method "\",\"path\":\"" path "\",\"inputSchema\":{\"type\":\"object\",\"properties\":{" properties "},\"required\":[" required "],\"additionalProperties\":false}}"
#define CONFIG "\"name\":" STR ",\"osType\":" OS_TYPE ",\"imagePath\":" IMAGE ",\"diskDirectory\":" STR ",\"templateName\":" STR ",\"templateId\":" STR ",\"ramMb\":" RAM ",\"hddGb\":" DISK ",\"cpuCores\":" INT ",\"gpuMode\":" INT ",\"gpuId\":" STR ",\"networkMode\":" INT ",\"netAdapter\":" NET_ADAPTER ",\"adminUser\":" STR ",\"adminPass\":" STR ",\"testMode\":" BOOL ",\"sshEnabled\":" BOOL ",\"sshDeployKey\":" BOOL ",\"isTemplate\":" BOOL
#ifdef _WIN32
#define DATA_DISK_EDIT "\"dataDiskSlot\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":3},\"dataDiskPath\":{\"type\":\"string\",\"description\":\"Existing VHDX path, or empty to detach.\"},\"dataDiskCreateGb\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":65536,\"description\":\"Create a blank disk in the VM directory.\"},"
#else
#define DATA_DISK_EDIT ""
#endif
#define EDIT DATA_DISK_EDIT "\"ramMb\":{\"type\":\"integer\",\"minimum\":4096,\"description\":\"Even MB, at least 4096.\"},\"cpuCores\":" INT ",\"hddGb\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"Grow the virtual disk of a stopped VM.\"},\"gpuMode\":" INT ",\"gpuId\":" STR ",\"networkMode\":" INT ",\"netAdapter\":" NET_ADAPTER
#define INPUT_ACTIONS "\"actions\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":128,\"items\":{\"type\":\"object\",\"properties\":{\"type\":{\"enum\":[\"move\",\"click\",\"button\",\"text\",\"unicode\",\"key\",\"scroll\"]},\"x\":" INT ",\"y\":" INT ",\"width\":" INT ",\"height\":" INT ",\"button\":" INT ",\"text\":" STR ",\"scan\":" INT ",\"down\":" BOOL ",\"extended\":" BOOL ",\"delta\":" INT "},\"required\":[\"type\"],\"additionalProperties\":false}}"

const char *asb_api_operations_json(void)
{
    return "{\"operations\":["
        OP("api_version","Read API version and platform capabilities.","GET","/version","","") ","
        OP("host_status","Read host capacity, available resources, and external network choices on Windows.","GET","/host","","") ","
        OP("vm_list","List VMs and their persistent VM IDs.","GET","/vms","","") ","
        OP("vm_status","Read a VM by its persistent VM ID.","GET","/vm-ids/{vm_id}",VM,"\"vm_id\"") ","
        OP("vm_create","Create a VM; validation and asynchronous provisioning are owned by the API.","POST","/vms",CONFIG,"\"name\",\"osType\"") ","
        OP("vm_edit","Edit a stopped, fully installed VM.","PUT","/vm-ids/{vm_id}",VM "," EDIT,"\"vm_id\"") ","
        OP("vm_start","Start a VM. Set openDisplay to false for windowless use. Snapshot and branch options require the host capability.","POST","/vm-ids/{vm_id}/start",VM ",\"snapIndex\":" INT ",\"branchIndex\":" INT ",\"branchName\":" STR ",\"openDisplay\":" BOOL,"\"vm_id\"") ","
        OP("vm_shutdown","Request graceful VM shutdown.","POST","/vm-ids/{vm_id}/shutdown",VM,"\"vm_id\"") ","
        OP("vm_stop","Force-stop a VM.","POST","/vm-ids/{vm_id}/stop",VM,"\"vm_id\"") ","
        OP("vm_delete","Delete a VM. Template IDs and template resources are rejected.","POST","/vm-ids/{vm_id}/delete",VM,"\"vm_id\"") ","
        OP("template_list","List completed templates and their persistent template IDs.","GET","/templates","","") ","
        OP("template_status","Read a template or template build by template ID.","GET","/template-ids/{template_id}",TEMPLATE,"\"template_id\"") ","
        OP("template_create","Create a template, using template-specific resource identity.","POST","/templates",CONFIG,"\"name\",\"osType\"") ","
        OP("template_delete","Delete a template or cancel its build. Ordinary VMs are rejected.","DELETE","/template-ids/{template_id}",TEMPLATE,"\"template_id\"") ","
        OP("display_status","Read passive viewer readiness and the saved display watcher setting. The setting is null until guest support is confirmed.","GET","/vm-ids/{vm_id}/display",VM,"\"vm_id\"") ","
        OP("display_configure","Configure an open viewer's fullscreen mode, supported with existing VMs. The optional automaticallyDisableExtraDisplays setting requires an updated Windows guest and is saved inside the VM. Provide at least one setting. Changes are asynchronous; read display_status to confirm.","PUT","/vm-ids/{vm_id}/display",VM ",\"automaticallyDisableExtraDisplays\":" BOOL ",\"fullscreen\":" BOOL,"\"vm_id\"") ","
        OP("display_open","Open or focus the local VM viewer when a host desktop is available.","POST","/vm-ids/{vm_id}/display",VM,"\"vm_id\"") ","
        OP("display_close","Close the local viewer without finishing agent input work.","DELETE","/vm-ids/{vm_id}/display",VM,"\"vm_id\"") ","
        OP("send_sas","Request Ctrl+Alt+Del in a Windows guest. Requires display_status.sasSupported. Asynchronous acceptance does not confirm that Windows displayed the security screen; guest failures are logged.","POST","/vm-ids/{vm_id}/sas",VM,"\"vm_id\"") ","
        OP("snapshot_list","Read snapshots, branches, and the current pointer.","GET","/vm-ids/{vm_id}/snapshots",VM,"\"vm_id\"") ","
        OP("snapshot_take","Take a snapshot of a stopped VM.","POST","/vm-ids/{vm_id}/snapshots",VM ",\"name\":" STR,"\"vm_id\"") ","
        OP("snapshot_delete","Delete a snapshot by integer index.","DELETE","/vm-ids/{vm_id}/snapshots/{snapshot_index}",VM ",\"snapshot_index\":" INT,"\"vm_id\",\"snapshot_index\"") ","
        OP("snapshot_rename","Rename a snapshot or a selected branch.","PUT","/vm-ids/{vm_id}/snapshots/{snapshot_index}",VM ",\"snapshot_index\":" INT ",\"name\":" STR ",\"branchIndex\":" INT,"\"vm_id\",\"snapshot_index\",\"name\"") ","
        OP("snapshot_delete_branch","Delete a branch by integer indices; -2 identifies the base snapshot.","DELETE","/vm-ids/{vm_id}/snapshots/{snapshot_index}/branches/{branch_index}",VM ",\"snapshot_index\":" INT ",\"branch_index\":" INT,"\"vm_id\",\"snapshot_index\",\"branch_index\"") ","
        OP("ssh_info","Read the VM loopback SSH connection details.","GET","/vm-ids/{vm_id}/sshInfo",VM,"\"vm_id\"") ","
        OP("ssh_open","Open a host-owned SSH session to the VM loopback endpoint. SSH has independent streaming I/O and does not claim desktop input or activate its overlay. Close the session when finished.","POST","/vm-ids/{vm_id}/ssh/sessions",VM ",\"command\":" STR,"\"vm_id\"") ","
        OP("ssh_read","Read incremental SSH stdout/stderr and exit state. Empty running output means the session is still working.","POST","/vm-ids/{vm_id}/ssh/sessions/{ssh_session_id}/read",VM ",\"ssh_session_id\":" STR ",\"timeoutMs\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":10000}","\"vm_id\",\"ssh_session_id\"") ","
        OP("ssh_write","Queue stdin for an SSH session, optionally closing stdin after the queued data is written. Use stdin text or stdinBase64 bytes.","POST","/vm-ids/{vm_id}/ssh/sessions/{ssh_session_id}",VM ",\"ssh_session_id\":" STR ",\"stdin\":" STR ",\"stdinBase64\":" STR ",\"closeStdin\":" BOOL,"\"vm_id\",\"ssh_session_id\"") ","
        OP("ssh_close","Close an SSH session and its local SSH process.","DELETE","/vm-ids/{vm_id}/ssh/sessions/{ssh_session_id}",VM ",\"ssh_session_id\":" STR,"\"vm_id\",\"ssh_session_id\"") ","
        OP("file_list","List files and directories on the host or in the VM. Omit path for the user's home directory. Use nextOffset to continue a listing.","POST","/vm-ids/{vm_id}/files/list",VM ",\"side\":{\"enum\":[\"host\",\"guest\"]},\"path\":" STR ",\"offset\":{\"type\":\"integer\",\"minimum\":0},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":512}","\"vm_id\",\"side\"") ","
        OP("file_transfer_start","Start or queue an asynchronous, network-independent file or directory copy. Both paths identify the exact source and destination; an existing destination is never overwritten. File bytes travel directly between host and guest. Symbolic links are not transferred. If a symbolic link is encountered without skipSymbolicLinks, the queued transfer fails with errorName symbolic_links_present. Ask whether to skip symbolic links or cancel unless the user already explicitly chose to skip them; retry with skipSymbolicLinks true only after that choice. Poll file_transfer_status for completion.","POST","/vm-ids/{vm_id}/files/transfers",VM ",\"direction\":{\"enum\":[\"toGuest\",\"fromGuest\"]},\"mode\":{\"enum\":[\"file\",\"directory\"]},\"hostPath\":" STR ",\"skipSymbolicLinks\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Set true only when the user has chosen to omit symbolic links. Otherwise leave false or omit; a directory containing symbolic links will be rejected.\"}" ",\"guestPath\":" STR,"\"vm_id\",\"direction\",\"mode\",\"hostPath\",\"guestPath\"") ","
        OP("file_transfer_batch","Queue multiple files and directories from the same source directory to the same destination directory. Each item names an immediate child and specifies file or directory mode. Returns individual transfer IDs; destinations are never overwritten. Symbolic links are not transferred. If a symbolic link is encountered without skipSymbolicLinks, the queued transfer fails with errorName symbolic_links_present. Ask whether to skip symbolic links or cancel unless the user already explicitly chose to skip them; retry with skipSymbolicLinks true only after that choice.","POST","/vm-ids/{vm_id}/files/transfers/batch",VM ",\"direction\":{\"enum\":[\"toGuest\",\"fromGuest\"]},\"hostPath\":" STR ",\"skipSymbolicLinks\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Set true only when the user has chosen to omit symbolic links. Otherwise leave false or omit; a directory containing symbolic links will be rejected.\"}" ",\"guestPath\":" STR ",\"items\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":" ASB_STRING(ASB_FILE_BATCH_MAX) ",\"items\":{\"type\":\"object\",\"properties\":{\"name\":" STR ",\"mode\":{\"enum\":[\"file\",\"directory\"]}},\"required\":[\"name\",\"mode\"],\"additionalProperties\":false}}","\"vm_id\",\"direction\",\"hostPath\",\"guestPath\",\"items\"") ","
        OP("file_transfer_list","List recent file transfers for the VM, including progress and completion status.","GET","/vm-ids/{vm_id}/files/transfers",VM,"\"vm_id\"") ","
        OP("file_transfer_status","Read transfer state, byte counts, speed, completed files and any error.","GET","/vm-ids/{vm_id}/files/transfers/{transfer_id}",VM "," TRANSFER,"\"vm_id\",\"transfer_id\"") ","
        OP("file_transfer_cancel","Cancel a transfer. Poll status until cancellation completes.","DELETE","/vm-ids/{vm_id}/files/transfers/{transfer_id}",VM "," TRANSFER,"\"vm_id\",\"transfer_id\"") ","
        OP("screenshot","Capture the most recent valid guest desktop frame at its native resolution, with the viewer open or closed. Capture is independent of input ownership and display transport mode. Display changes can cause a capture to fail; the caller may retry.","POST","/vm-ids/{vm_id}/screenshot",VM ",\"timeoutMs\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":10000}","\"vm_id\"") ","
        OP("input_status","Read exclusive human/agent control, task status, cursor, and viewer presence.","GET","/vm-ids/{vm_id}/input",VM,"\"vm_id\"") ","
        OP("input_request_control","Begin desktop work with self-reported identity, model vendor, model, and purpose. Paused work requires the human to Return control.","POST","/vm-ids/{vm_id}/input/control",VM ",\"identity\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":80},\"vendor\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":80},\"model\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":80},\"purpose\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":300}","\"vm_id\",\"identity\",\"vendor\",\"model\",\"purpose\"") ","
        OP("input_wait_for_control","Wait for the human to return control to unfinished desktop work, without injecting or forcing takeover.","POST","/vm-ids/{vm_id}/input/wait",VM ",\"timeoutMs\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":60000}","\"vm_id\"") ","
        OP("input_finish","Finish or acknowledge cancelled desktop work; release agent input and hide its overlay.","DELETE","/vm-ids/{vm_id}/input/control",VM,"\"vm_id\"") ","
        OP("input","Send mouse and keyboard actions through the shared host input controller and existing guest input path. Keys are PC set-1; coordinates use native screenshot pixels. Text uses physical keys with the host layout; unicode sends text directly through the guest OS. Older agents ignore unicode actions.","POST","/vm-ids/{vm_id}/input",VM "," INPUT_ACTIONS,"\"vm_id\",\"actions\"") ","
        OP("host_shutdown","Stop AppSandbox. Active VMs prevent shutdown unless force is explicitly true.","POST","/shutdown","\"force\":" BOOL,"")
        "]}";
}
