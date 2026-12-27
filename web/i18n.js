/* Minimal English -> Simplified Chinese localization layer.
 * English source strings act as keys so the HTML/JS stay readable and English
 * remains the fallback. Set localStorage['appsandbox.lang'] to 'en' or 'zh-CN'
 * to override automatic detection from navigator.language.
 */
(() => {
    'use strict';

    const STORAGE_KEY = 'appsandbox.lang';
    const zh = {
        // Toolbar / library
        'Swarm Manager': '集群管理器',
        'Launch Swarm Manager': '启动集群管理器',
        'Exit Swarm Manager': '退出集群管理器',
        'Windowed': '窗口模式',
        'Fullscreen': '全屏',
        'Full Screen on ': '全屏显示于 ',
        'Main': '主视图',
        'Main pane size': '主窗格大小',
        'Enter fullscreen': '进入全屏',
        'Exit fullscreen': '退出全屏',
        'Show Log': '显示日志',
        'Start VMs': '启动虚拟机',
        'New Sandbox': '新建沙盒',
        'Name': '名称',
        'OS': '操作系统',
        'Status': '状态',
        'CPU': 'CPU',
        'RAM': '内存',
        'Disk': '磁盘',
        'GPU': 'GPU',
        'Network': '网络',
        'Snapshot': '快照',
        'Disk progress': '磁盘进度',
        'Snapshots': '快照',
        'Choose another VM title to swap': '选择另一个虚拟机标题进行交换',
        'Drop on a viewer to swap': '拖放到查看器上以交换位置',
        ' — Drag to swap, or click two titles': ' — 拖动以交换，或点击两个标题',
        'Swap ': '交换 ',
        ' with another viewer': ' 与另一个查看器',
        'Stacked rows': '堆叠行',
        'Main left': '主视图在左',
        'Main right': '主视图在右',
        'Main top': '主视图在上',
        'Main bottom': '主视图在下',
        'No sandboxes yet': '暂无沙盒',
        'Create your first sandbox': '创建你的第一个沙盒',
        'No running VMs': '没有运行中的虚拟机',
        'No stopped VMs': '没有已停止的虚拟机',
        'Choose VMs to start': '选择要启动的虚拟机',
        'Start': '启动',
        'Start ': '启动 ',
        ' VM': ' 台虚拟机',
        ' VMs': ' 台虚拟机',
        'Show all viewers': '显示所有查看器',
        'Enlarge viewer': '放大查看器',
        'Window Options': '窗口选项',

        // Common buttons / words
        'Cancel': '取消',
        'Done': '完成',
        'Close': '关闭',
        'Save': '保存',
        'Edit': '编辑',
        'Edit ': '编辑 ',
        'Delete': '删除',
        'Confirm': '确认',
        'Confirm Delete': '确认删除',
        'Enable': '启用',
        'Open': '打开',
        'OK': '确定',
        'Retry': '重试',
        'Copy': '复制',
        'Copy URL': '复制网址',
        'Copy prompt': '复制提示词',
        'Copy path': '复制路径',
        'Browse…': '浏览…',
        'Browse...': '浏览...',
        'Location…': '位置…',
        'None': '无',
        'Auto': '自动',
        'Default': '默认',
        'Default GPU': '默认 GPU',
        'Software': '软件渲染',
        'Software (WARP)': '软件渲染 (WARP)',
        'NAT': 'NAT',
        'External': '外部',
        'Internal': '内部',
        'Adapter': '适配器',
        'Adapter or switch': '适配器或交换机',
        'Unavailable': '不可用',
        'Unknown version': '版本未知',
        'Copied to clipboard': '已复制到剪贴板',
        'Press ⌘C to copy': '按 ⌘C 复制',
        'Press Ctrl+C to copy': '按 Ctrl+C 复制',
        'MCP online': 'MCP 在线',
        'MCP offline': 'MCP 离线',
        'Connection details for ': '连接详情：',
        'The local MCP server is unavailable': '本地 MCP 服务不可用',
        "Don't show this again": '不再显示此提示',
        'Name:': '名称：',
        'Folder:': '文件夹：',
        'Host: ': '主机：',
        'Free: ': '可用空间：',
        'GPU: ': 'GPU：',
        'Current: ': '当前：',
        'Branch name:': '分支名称：',
        'Snapshot name:': '快照名称：',
        'Enter a new name:': '输入新名称：',
        'Copy ': '复制 ',

        // MCP dialog
        'Connect an AI client': '连接 AI 客户端',
        'Client on this computer': '本机上的客户端',
        'ChatGPT desktop': 'ChatGPT 桌面版',
        'Codex CLI': 'Codex CLI',
        'Claude Code': 'Claude Code',
        'GitHub Copilot in VS Code': 'VS Code 中的 GitHub Copilot',
        'Other MCP client': '其他 MCP 客户端',
        'Streamable HTTP server URL': 'Streamable HTTP 服务器地址',
        'Try a read-only tool call': '尝试一次只读工具调用',
        'Connection file': '连接文件',
        'Keep the token private. It grants control of your VMs. The server accepts connections only from this computer.':
            '请妥善保管令牌，它可控制你的虚拟机。服务器仅接受来自本机的连接。',
        'In ChatGPT desktop, go to Settings → MCP servers → Add server. Choose Streamable HTTP, name the server appsandbox and paste the URL above.':
            '在 ChatGPT 桌面版中进入「设置 → MCP 服务器 → 添加服务器」，选择 Streamable HTTP，名称填 appsandbox，并粘贴上方网址。',
        'Save and select Restart. Type /mcp in the composer to check the connection. ChatGPT web cannot connect directly to this local address.':
            '保存并选择「重启」。在输入框中输入 /mcp 检查连接。ChatGPT 网页版无法直接连接此本地地址。',
        'App Sandbox generates a new token each time it starts. ': 'App Sandbox 每次启动都会生成新令牌。',
        'Rerun the launch command to refresh it.': '重新运行启动命令以刷新令牌。',
        'Update the header after each restart.': '每次重启后请更新请求头。',
        ' If the port changes, update the server URL too.': ' 如果端口变化，也请更新服务器地址。',
        'Add an MCP server called appsandbox. Choose Streamable HTTP and paste the server URL above.':
            '添加名为 appsandbox 的 MCP 服务器，选择 Streamable HTTP 并粘贴上方服务器地址。',
        'Open the connection file below. Set the Authorization header to Bearer followed by a space and the token value without quotes.':
            '打开下方连接文件，将 Authorization 请求头设为 Bearer 加一个空格和不含引号的令牌值。',
        'Open a local Copilot session. Run Chat: Open Customizations and enable appsandbox under MCP Servers.':
            '打开本地 Copilot 会话，运行「Chat: Open Customizations」并在 MCP 服务器下启用 appsandbox。',
        'Type /mcp in the client and check that appsandbox is connected.':
            '在客户端输入 /mcp，确认 appsandbox 已连接。',
        'Quit VS Code completely. In ': '完全退出 VS Code。在 ',
        ', open your project folder and run this': ' 中打开项目文件夹并运行：',
        'Run this in ': '在 ',
        ' to load the current token and launch the client.': ' 中运行以下命令以加载当前令牌并启动客户端。',
        ', register the server once for your Codex user account.': '，为你的 Codex 账号一次性注册该服务器。',
        ', open your project folder and run this once. Keep the single quotes so Claude Code reads the token when it starts.':
            '，打开项目文件夹并运行一次。请保留单引号，以便 Claude Code 启动时读取令牌。',
        'Use the App Sandbox vm_list tool to list my VMs and their current states. Make no changes.':
            '使用 App Sandbox 的 vm_list 工具列出我的虚拟机及其当前状态，不要做任何更改。',

        // Log / prerequisites
        'App Sandbox Log': 'App Sandbox 日志',
        'Virtual Machine Platform Required': '需要启用虚拟机平台',
        'App Sandbox requires the <strong>Virtual Machine Platform</strong> Windows feature to create and run VMs. This feature is not currently enabled.':
            'App Sandbox 需要 Windows 的<strong>虚拟机平台</strong>功能来创建和运行虚拟机。当前未启用该功能。',
        'Enabling Virtual Machine Platform…': '正在启用虚拟机平台…',
        'Restart required': '需要重启',
        'Windows will restart to finish enabling Virtual Machine Platform.': 'Windows 将重启以完成虚拟机平台的启用。',

        // Create sandbox modal
        'Windows 11': 'Windows 11',
        'Ubuntu 26.04 LTS': 'Ubuntu 26.04 LTS',
        'macOS 27': 'macOS 27',
        'Operating system': '操作系统',
        'Installation source': '安装来源',
        'Download automatically': '自动下载',
        'Use cached image': '使用已缓存镜像',
        'Choose ISO': '选择 ISO',
        'Create from template': '从模板创建',
        'Choose a template': '选择模板',
        'Choose a template.': '请选择一个模板。',
        'Path to ISO': 'ISO 路径',
        'Installation image path': '安装镜像路径',
        'No templates for this OS yet. Choose a download or local image, then select Build Template.':
            '此操作系统还没有模板。请选择下载或本地镜像，然后点击「生成模板」。',
        'Sandbox name': '沙盒名称',
        'Hardware': '硬件',
        'CPU cores': 'CPU 核心数',
        'Memory (MB)': '内存 (MB)',
        'Disk (GB)': '磁盘 (GB)',
        'Graphics': '图形',
        'Dedicated GPU memory (MiB)': '专用 GPU 显存 (MiB)',
        'Dedicated GPU memory:': '专用 GPU 显存：',
        'Template builds use Software (WARP).': '生成模板时使用软件渲染 (WARP)。',
        'Default and minimum: ': '默认与最小值：',
        'Guest access': '客户机访问',
        'Username': '用户名',
        'Password': '密码',
        'Confirm password': '确认密码',
        'Hold to show passwords': '按住以显示密码',
        'Test mode': '测试模式',
        'SSH Server': 'SSH 服务器',
        'SSH server': 'SSH 服务器',
        'Deploy SSH key': '部署 SSH 密钥',
        'Build Template': '生成模板',
        'Create Sandbox': '创建沙盒',
        'Create': '创建',
        'HDD Location': '磁盘位置',
        'HDD Location: ': '磁盘位置：',
        'Choose an existing folder. Disks are stored in a subfolder named after the VM.':
            '选择一个现有文件夹。磁盘将存放在以虚拟机名称命名的子文件夹中。',
        'Disk directory cannot contain control characters.': '磁盘路径不能包含控制字符。',
        'Disk folder must be an absolute path.': '磁盘文件夹必须是绝对路径。',
        'Disk folder contains invalid characters.': '磁盘文件夹包含无效字符。',
        'Choose an ISO file.': '请选择一个 ISO 文件。',
        'Templates require a Windows or macOS guest.': '模板仅支持 Windows 或 macOS 客户机。',
        'Passwords do not match.': '两次输入的密码不一致。',
        'Disk size must be a whole number of at least ': '磁盘大小必须是至少为 ',
        'RAM must be a whole number of at least ': '内存必须是至少为 ',
        'RAM must be an even number of at least 4096 MB.': '内存必须是不小于 4096 MB 的偶数。',
        'CPU cores must be a whole number of at least 1.': 'CPU 核心数必须是至少为 1 的整数。',
        'Disk folder is unavailable.': '磁盘文件夹不可用。',
        'Checking disk folder...': '正在检查磁盘文件夹…',
        'VM name is required.': '请输入沙盒名称。',
        'Ubuntu hostname must be lowercase.': 'Ubuntu 主机名必须为小写。',
        'VM name can only contain letters, digits, and hyphens.': '沙盒名称只能包含字母、数字和连字符。',
        'VM name cannot be only digits.': '沙盒名称不能全是数字。',
        'VM name cannot start or end with a hyphen.': '沙盒名称不能以连字符开头或结尾。',
        'A VM with this name already exists.': '已存在同名沙盒。',
        'A template with this name already exists.': '已存在同名模板。',
        "s clear which OS": 's 明确所属操作系统',
        'Username is required.': '请输入用户名。',
        'Username must be a string.': '用户名必须是字符串。',
        'Username cannot contain NUL characters.': '用户名不能包含 NUL 字符。',
        'Username contains invalid Unicode.': '用户名包含无效的 Unicode 字符。',
        'Username is a reserved name.': '用户名是系统保留名称。',
        'Username contains invalid characters.': '用户名包含无效字符。',
        'Username cannot exceed 20 characters.': '用户名不能超过 20 个字符。',
        'Username cannot be only dots or spaces.': '用户名不能只由点或空格组成。',
        'Username cannot end with a period.': '用户名不能以句点结尾。',
        'Password is required.': '请输入密码。',
        'Password cannot contain NUL characters.': '密码不能包含 NUL 字符。',
        'Password contains invalid Unicode.': '密码包含无效的 Unicode 字符。',
        'Password is too long (max 255 bytes).': '密码过长（最多 255 字节）。',
        'Dedicated GPU memory must be at least ': '专用 GPU 显存至少为 ',
        'Choose a whole number of MiB within the supported limit.': '请在支持范围内输入整数 MiB。',
        ' | VMs allocated: ': ' | 虚拟机已分配：',
        ' | VMs using: ': ' | 虚拟机占用：',
        ' cores | VMs using: ': ' 核 | 虚拟机占用：',
        ' MB | VMs using: ': ' MB | 虚拟机占用：',
        ' MB of memory': ' MB 内存',
        'Virtual CPU cores': '虚拟 CPU 核心数',
        'Virtual disk size': '虚拟磁盘大小',
        'Network mode': '网络模式',
        'Checking...': '正在检查…',
        'Downloading': '下载中',
        'Downloads ': '下载 ',
        'Estimating download speed and time remaining…': '正在估算下载速度和剩余时间…',
        'Waiting for download': '等待下载',
        'Checking image…': '正在检查镜像…',
        'Verifying image…': '正在校验镜像…',
        'Staging files…': '正在准备文件…',
        'Building Template': '正在生成模板',
        'Building Template ': '正在生成模板 ',
        'Building Disk': '正在生成磁盘',
        'Shutting Down': '正在关机',
        'Initializing display': '正在初始化显示',
        'Connecting display': '正在连接显示',
        'Installing ': '正在安装 ',
        'Booting ': '正在启动 ',
        'Snapshot ': '快照 ',
        'Display ': '显示 ',
        'Edit settings when stopped': '停止后可编辑设置',
        'Delete sandbox and disks': '删除沙盒及磁盘',
        'Delete template': '删除模板',
        'Delete template ': '删除模板 ',
        'Cancel Template Build': '取消生成模板',
        'Force Stop': '强制停止',
        'Force stop immediately': '立即强制停止',
        'Shut down gracefully': '正常关机',
        'Open the VM display': '打开虚拟机显示窗口',
        'Start the VM': '启动虚拟机',
        'Increased disk size': '已增大磁盘大小',
        'Increase Disk Size?': '增大磁盘大小？',
        'Increasing the disk to ': '将磁盘增大至 ',
        ' GB is permanent. You cannot reduce its size afterward.': ' GB 后不可撤销，之后无法缩小磁盘。',
        'Increase Disk Size': '增大磁盘大小',
        'Cancel Disk Size Increase': '取消增大磁盘',
        'Increasing disk size…': '正在增大磁盘大小…',
        'Disk growth requires a VM without snapshots or branches.': '扩容磁盘要求虚拟机没有快照或分支。',
        'Only fully installed, stopped VMs can be edited.': '只能编辑已完整安装且已停止的虚拟机。',
        'These settings changed in another interface. Reopen this editor to review the latest values.':
            '这些设置在其他界面中被修改。请重新打开编辑器查看最新值。',
        'The VM is no longer available.': '该虚拟机已不可用。',
        'Stop the VM to select a different disk or manage snapshots.': '请先停止虚拟机，再选择其他磁盘或管理快照。',
        'No snapshots. This VM uses its original disk.': '暂无快照。此虚拟机使用原始磁盘。',
        'The next start resumes the current disk. A frozen disk will start in a new branch.':
            '下次启动将恢复当前磁盘。冻结的磁盘将在新分支中启动。',
        'The next start resumes this branch.': '下次启动将恢复此分支。',
        'The next start creates a new branch from this disk.': '下次启动将从此磁盘创建新分支。',
        'New branch on start': '启动时新建分支',
        'Original disk': '原始磁盘',
        'Snapshots changed. Select the disk again.': '快照已变更，请重新选择磁盘。',
        'Snapshots Changed': '快照已变更',
        'Select the disk again before starting the VM.': '启动虚拟机前请重新选择磁盘。',
        'New Snapshot': '新建快照',
        'Create a new snapshot of the base disk. Snapshots are frozen points in time that you can create independent branches from.':
            '为基础磁盘创建新快照。快照是冻结的时间点，可从中创建独立分支。',
        'Rename': '重命名',
        'Delete Snapshot': '删除快照',
        'Delete Branch': '删除分支',
        'New Branch': '新建分支',
        'New Branch for ': '为 ',
        'A new branch will be created from ': '将从此位置创建新分支：',
        ' [new branch]': ' [新分支]',
        ' (current)': '（当前）',

        // Status words
        'Running': '运行中',
        'Starting': '启动中',
        'Stopped': '已停止',
        'Shutting down': '正在关机',
        'Installing': '安装中',
        'Booting': '正在引导',
        'Building': '生成中',
        'Downloading ': '下载 ',
        'Reconnecting…': '正在重新连接…',

        // Viewer / agent / input controls
        'File transfer': '文件传输',
        'Clipboard': '剪贴板',
        'Microphone': '麦克风',
        'Audio': '音频',
        'Terminal': '终端',
        'PowerShell': 'PowerShell',
        'Columns': '列',
        'Grid': '网格',
        'Base': '基础',
        'Boot': '引导',
        'Agent connected': '代理已连接',
        'Agent disconnected': '代理已断开',
        'Agent offline': '代理离线',
        'Microphone shared — guest capture active': '麦克风已共享 — 客户机正在采集',
        'Microphone shared — guest capture idle': '麦克风已共享 — 客户机采集空闲',
        'Microphone shared — guest capture status unavailable': '麦克风已共享 — 无法获取客户机采集状态',
        'Microphone paused': '麦克风已暂停',
        'Microphone muted': '麦克风已静音',
        'Share microphone': '共享麦克风',
        'Unmute audio': '取消静音',
        'Mute audio': '静音',
        'Stop sharing clipboard': '停止共享剪贴板',
        'Share clipboard': '共享剪贴板',
        'Installing OpenSSH in the guest…': '正在客户机中安装 OpenSSH…',
        'SSH install failed': 'SSH 安装失败',
        'SSH unavailable': 'SSH 不可用',
        'Open SSH terminal on localhost:': '在本机打开 SSH 终端：',
        'Viewer options': '查看器选项',
        'Take control': '接管控制',
        'Return control': '交还控制',

        // Windows 11 Home from Microsoft / Ubuntu / macOS download choices
        'Windows 11 Home from Microsoft': '从 Microsoft 下载 Windows 11 家庭版',
        'Ubuntu 26.04 LTS from Canonical': '从 Canonical 下载 Ubuntu 26.04 LTS',
        'macOS 27 from Apple': '从 Apple 下载 macOS 27',

        // File explorer
        'Host directory': '主机目录',
        'Guest directory': '客户机目录',
        'Search folder': '搜索文件夹',
        'Search host folder': '搜索主机文件夹',
        'Search VM folder': '搜索虚拟机文件夹',
        'Clear folder search': '清除文件夹搜索',
        'Transfer history': '传输记录',
        'No transfers': '暂无传输任务',
        'No matching files or directories': '没有匹配的文件或目录',
        'Symbolic link': '符号链接',
        'Symbolic links were found. Skip them on retry, or cancel the transfer.':
            '发现符号链接。重试时请选择跳过，或取消传输。',
        'Send to VM': '发送到虚拟机',
        'Save to host': '保存到主机',
        'To VM': '到虚拟机',
        'To host': '到主机',
        'Hide hidden and dot files': '隐藏隐藏文件和点文件',
        'Show hidden and dot files': '显示隐藏文件和点文件',
        'No sort': '不排序',
        'Sort or filter by modification date': '按修改日期排序或筛选',
        'Enter a valid range.': '请输入有效范围。',
        'Select up to ': '单次最多选择 ',
        ' files and folders at a time.': ' 个文件和文件夹。',
        ' symbolic link': ' 个符号链接',
        'Clear completed': '清除已完成',
        'Clear': '清除',
        'Skip symbolic links': '跳过符号链接',
        'Skip': '跳过',
        'Cancel': '取消',
        'Error': '错误',
        'Done': '完成',
        'Modified': '修改时间',
        'Size': '大小',
        'Name': '名称',
        'Type': '类型',
        'Hidden files': '隐藏文件',
        'Filter': '筛选',
        'Search': '搜索',
        'Refresh': '刷新',
        'New folder': '新建文件夹',
        'Copy to': '复制到',
        'Move to': '移动到',
        'Rename': '重命名',
        'Delete': '删除',

        // Native / misc
        'File transfers are in progress': '文件传输正在进行',
        'Force Stop will cancel active and queued file transfers. Are you sure you want to force stop this VM?':
            '强制停止将取消进行中和排队中的文件传输。确定要强制停止此虚拟机吗？',
        'The VM action could not complete.': '虚拟机操作未能完成。',
        'Check the local API or headless.log for the VM\'s current state.': '请查看本地 API 或 headless.log 了解虚拟机当前状态。',
        'Open AppSandbox to check the VM\'s current state.': '请打开 AppSandbox 查看虚拟机当前状态。',
        'Quit during macOS setup?': '要在 macOS 安装过程中退出吗？',
        'Quit during an OS image download?': '要在系统镜像下载过程中退出吗？',
        'Keep AppSandbox Open': '保持 AppSandbox 打开',
        'Quit': '退出',
        'Quit AppSandbox': '退出 AppSandbox',
        'Show AppSandbox': '显示 AppSandbox',
        'Headless API': '无界面 API',
        'No sandboxes': '暂无沙盒',
        'Sandboxes': '沙盒',
        'Connect': '连接',
        'Shutdown': '关机',
        'Start': '启动',
        'Display': '显示',
        'Microphone shared': '麦克风已共享',
        'Enter fullscreen': '进入全屏',
        'Exit fullscreen': '退出全屏',
        // File explorer extra labels
        'Host directory': '主机目录',
        'Guest directory': '客户机目录',
        'Up': '上一级',
        'Go': '前往',
        'More': '更多',
        'Send to VM': '发送到虚拟机',
        'Save to host': '保存到主机',
        'Transfers': '传输',
        'Transfer history (': '传输记录（',
        ' active)': ' 项进行中）',
        'Clear history': '清除记录',
        'Symbolic links detected': '检测到符号链接',
        'Cancel transfer': '取消传输',
        'Skip symbolic links': '跳过符号链接',
        'Sort': '排序',
        'Minimum': '最小值',
        'Maximum': '最大值',
        'Apply': '应用',
        'Oldest first': '最早优先',
        'Smallest first': '最小优先',
        'Newest first': '最新优先',
        'Largest first': '最大优先',
        'From': '从',
        'Through': '至',
        'Min (MB)': '最小 (MB)',
        'Max (MB)': '最大 (MB)',
        'Directory': '目录',
        'File': '文件',
        'Unsupported': '不支持',
        'Queued': '排队中',
        'Transferring': '传输中',
        'Cancelling': '正在取消',
        'Completed': '已完成',
        'Cancelled': '已取消',
        'Failed': '失败',
        'To: ': '目标：',
        ' files)': ' 个文件）',
        ' skipped': ' 已跳过',
        ' symbolic link': ' 个符号链接',
        'Size ▾': '大小 ▾',
        'Modified ▾': '修改时间 ▾',
        'Windows feature': 'Windows 功能',
        'Disk location': '磁盘位置',
        'Snapshots and branches': '快照与分支',
        'Disable Secure Boot and enable test-signing (required to load the test-signed guest drivers)':
            '禁用安全启动并启用测试签名（加载测试签名的客户机驱动所必需）',
        "Exposes the VM's sshd on a host-loopback port, tunnelled over vsock":
            '通过 vsock 隧道将虚拟机的 sshd 暴露到主机回环端口',
        'Deploy the AppSandbox SSH public key so you can connect with key auth (requires SSH Server)':
            '部署 AppSandbox SSH 公钥以便使用密钥认证连接（需要启用 SSH 服务器）',
        'App Sandbox requires the': 'App Sandbox 需要',
        'Virtual Machine Platform': '虚拟机平台',
        'Windows feature to create and run VMs. This feature is not currently enabled.':
            '功能来创建和运行虚拟机。当前未启用该功能。',

        // Remaining static labels
        'CPU Cores:': 'CPU 核心数：',
        'RAM Size:': '内存大小：',
        'Disk Size:': '磁盘大小：',
        'GPU:': 'GPU：',
        'Network:': '网络：',
        'MB': 'MB',
        'GB': 'GB',
        'MiB': 'MiB',
        'Swarm Manager layout': '集群管理器布局',
        'Host': '主机',
        'Virtual machine': '虚拟机',
        'File or directory': '文件或目录',
        'Symbolic links were found in the selected items or their paths. Skip the links and copy the remaining items, or cancel. If no items remain, nothing will be copied.':
            '所选项目或其路径中包含符号链接。请选择跳过链接并复制其余项目，或取消操作。如果没有剩余项目，将不会复制任何内容。',
        'API': 'API',
        'Automatically disable non AppSandbox displays': '自动关闭非 AppSandbox 的显示器',
        'Borderless fullscreen': '无边框全屏',
        'Match window size': '匹配窗口大小',
        'Send Ctrl+Alt+Del': '发送 Ctrl+Alt+Del',
        'Share microphone ›': '共享麦克风 ›',
        'Stop agent': '停止代理',
        'Transmit Keyboard Hotkeys': '发送键盘快捷键',
        'Use HDR': '使用 HDR',
        'What the agent is doing:': '代理正在执行的操作：'

    };

    function detectLang() {
        try {
            const saved = localStorage.getItem(STORAGE_KEY);
            if (saved === 'en' || saved === 'zh-CN') return saved;
        } catch (_) { /* storage may be unavailable */ }
        const nav = (navigator.language || '').toLowerCase();
        return nav.startsWith('zh') ? 'zh-CN' : 'en';
    }

    let currentLang = detectLang();

    function isChinese() { return currentLang === 'zh-CN'; }

    function t(value, vars) {
        if (value === null || value === undefined) return '';
        const text = String(value);
        let out = isChinese() && Object.prototype.hasOwnProperty.call(zh, text) ? zh[text] : text;
        if (vars) {
            out = out.replace(/\{(\w+)\}/g, (match, key) =>
                Object.prototype.hasOwnProperty.call(vars, key) ? String(vars[key]) : match);
        }
        return out;
    }

    const TRANSLATABLE_ATTRS = ['title', 'aria-label', 'placeholder', 'alt'];
    const SKIP_TAGS = new Set(['SCRIPT', 'STYLE', 'PRE', 'CODE', 'SVG']);

    function applyI18n(root) {
        if (!isChinese()) return;
        const doc = root || document;
        const walker = document.createTreeWalker(doc.documentElement || doc,
            NodeFilter.SHOW_TEXT, {
                acceptNode(node) {
                    const p = node.parentElement;
                    if (!p || SKIP_TAGS.has(p.tagName) || p.closest('svg')) return NodeFilter.FILTER_REJECT;
                    return node.nodeValue && node.nodeValue.trim() ? NodeFilter.FILTER_ACCEPT : NodeFilter.FILTER_REJECT;
                }
            });
        const textNodes = [];
        let node;
        while ((node = walker.nextNode())) textNodes.push(node);
        for (const textNode of textNodes) {
            const raw = textNode.nodeValue;
            const trimmed = raw.trim();
            if (Object.prototype.hasOwnProperty.call(zh, trimmed)) {
                textNode.nodeValue = raw.replace(trimmed, zh[trimmed]);
            }
        }
        const elements = doc.querySelectorAll('*');
        for (const el of elements) {
            if (el.closest('svg')) continue;
            for (const attr of TRANSLATABLE_ATTRS) {
                const value = el.getAttribute(attr);
                if (value && Object.prototype.hasOwnProperty.call(zh, value)) {
                    el.setAttribute(attr, zh[value]);
                }
            }
        }
    }

    function toggleLanguage() {
        try { localStorage.setItem(STORAGE_KEY, isChinese() ? 'en' : 'zh-CN'); } catch (_) { /* ignore */ }
        location.reload();
    }

    function installLanguageButton() {
        const bar = document.querySelector('.library-bar');
        if (!bar || document.getElementById('btn-language')) return;
        const btn = document.createElement('button');
        btn.id = 'btn-language';
        btn.type = 'button';
        btn.textContent = isChinese() ? 'EN' : '中文';
        btn.title = isChinese() ? 'Switch to English' : '切换到中文';
        btn.setAttribute('aria-label', btn.title);
        btn.addEventListener('click', toggleLanguage);
        bar.appendChild(btn);
    }

    function init() {
        document.documentElement.lang = currentLang === 'zh-CN' ? 'zh-CN' : 'en';
        if (document.readyState === 'loading') {
            document.addEventListener('DOMContentLoaded', () => {
                applyI18n(document);
                installLanguageButton();
            });
        } else {
            applyI18n(document);
            installLanguageButton();
        }
    }

    window.I18N = { t, isChinese, currentLang: () => currentLang, toggleLanguage, applyI18n, zh };
    window.t = t;
    window.toggleLanguage = toggleLanguage;
    init();
})();
