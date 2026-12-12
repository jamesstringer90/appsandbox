# Windows HDV Vulkan performance

## Shadow of the Tomb Raider, December 12, 2026

The Windows 11 VM used 10 virtual CPUs, 16 GiB of RAM and an 8 GiB GPU budget. The host ran an NVIDIA GeForce RTX 5090 Laptop GPU with driver 621.24. The App Sandbox viewer received a 1920 × 1080 FP16 surface from the Vulkan worker.

### Overlap command preparation with GPU execution

At the cave exit, the game counter rose from **11 to 21 FPS**. Viewer updates increased **1.95×**. To reproduce, select Continue, release input before loading ends and leave the camera facing the palm tree and valley. Wait for the loading indicator to disappear. The graphics preset was not recorded for this pair.

| Driver | Viewer frame sequence | Elapsed | Viewer updates/s | Mean interval |
|---|---|---:|---:|---:|
| 0.1.15.55 | 84971 → 85097 | 11.79 s | 10.69 | 93.6 ms |
| 0.1.15.56 | 3510 → 3759 | 11.92 s | 20.89 | 47.9 ms |

Previously, the worker waited for GPU completion before returning from execution. The worker can now submit a batch at a command list boundary and prepare later commands while the GPU executes it. The guest scheduler checks the completion record before signaling the Windows fence. CPU readbacks still wait for the results they consume.

The same build reduced the work between submissions. Compatible draws share a render pass, independent transfers can run without an intervening barrier, and descriptor sets are allocated together. The worker batches writes for the offset tables and reuses compatible descriptor sets. Reusing address lookups avoids rebuilding the buffer index for every submission. The measurement covers the combined changes. It does not isolate the contribution of each change.

For each run, six viewer captures sampled the frame sequence and the in-game counter over roughly 12 seconds with tracing off. The interval is elapsed time divided by sequence increments. It measures viewer throughput and cannot identify single-frame stalls. Seventeen targeted vkd3d-proton tests passed on 0.1.15.56, including queue waits, fences, descriptor tables, render passes and queries.

### Reuse Vulkan allocations and reduce descriptor contention

At the same cave exit, 0.1.15.57 delivered **21.76 viewer updates/s** (3162 → 3417 in 11.72 seconds, 46.0 ms per update). The game counter showed 21–22 FPS. The increase over 0.1.15.56 was about 4% in this short comparison. The clearest gain was the reduction in allocation and paging work.

| Worker thread events in 500 ms | 0.1.15.56 | 0.1.15.57 |
|---|---:|---:|
| DxgKrnl DeviceAllocation starts | 309 | 0 |
| DxgKrnl PagingQueuePacket starts | 1236 | 0 |

On 0.1.15.56, allocation stacks led back to `prepareDispatches`. There were 251 descriptor offset buffer allocations through `newBuffer` and 58 comparison depth image allocations through `makeImage`. These objects were being created in the submission path even when their storage requirements repeated.

The worker now recycles descriptor storage after the queue timeline confirms completion. Overlapping submissions can use separate ranges of the existing private heap. A shader resource view retains its comparison image and the worker refreshes its contents before use. Compatible consecutive draws can share a read-only comparison copy within a render pass. The worker also groups lists while the previous batch is in flight.

In the guest, attachment reads take a shared lock on the relevant heap. Consecutive descriptor copies between the same heaps reuse ordered locks. Across the game's threads, matched waits with `readAttachment` on the stack fell from 519 to 5 in one-second samples. The corresponding total blocked thread time fell from 21.14 ms to 0.23 ms. Several threads can wait simultaneously, so these totals cannot be subtracted from a frame time.

Both runs used WPR CPU and GPU profiles. In each host trace, count worker events from 2.0 to 2.5 seconds. In each guest trace, pair waiting context switches with ReadyThread and switch-in events from 2.0 to 3.0 seconds. Resolve stacks using each build's symbols. Both pairs of traces reported zero lost events. Frame rates above were measured separately with WPR off. All 28 targeted vkd3d-proton tests passed on 0.1.15.57.

### Frame timing on 0.1.15.57

A second capture at the cave exit recorded only DXGI events in the guest and DxgKrnl base and scheduler events on the host. Both ETW sessions reported zero lost events. The guest game log confirmed DirectX 12 and a 1920 × 1080 backbuffer.

The game issued 351 successful presents and 351 test calls in about 16 seconds. Excluding calls with the `DXGI_PRESENT_TEST` flag gave **21.75 FPS** over 350 intervals. During this capture the viewer advanced 255 frames in 11.68 seconds, or 21.83 updates/s.

| Guest measurement | Median | 95th percentile | 99th percentile |
|---|---:|---:|---:|
| Time between successive presents | 45.72 ms | 52.10 ms | 55.77 ms |
| Time inside Present | 0.053 ms | 0.100 ms | 0.130 ms |

Most frame time elapsed between presents. On the host, matching DxgKrnl type 0 queue packets by context and submission sequence gave 9,933 complete intervals on the worker's main hardware queue. Merging overlapping intervals left 7.86 seconds without an outstanding type 0 packet over 16.07 seconds. This measures gaps on one queue. Other queues can still be executing.

In the separate 500 ms WPR sample, that queue had 251 ms of gaps over 485 ms of matched packets. Context switches showed the worker thread scheduled for about 207 ms of those gaps. Sampled stacks in the gaps included `prepareDispatches`, `submitBatch` and `encodeDraw`. The release symbols resolved calls to `vkQueueSubmit`, `vkCmdBeginRenderingKHR` and individual `vkUpdateDescriptorSets` writes. This identifies CPU command preparation as a source of delay. Sample counts do not measure the duration of individual Vulkan calls.

### Eliminate repeated completion requests

On 0.1.15.57, the game made **8,509 completion queries** among 14,097 successful driver RPCs in 16.38 seconds. The median completion query took 0.99 ms. These requests carried no command payload. Each incomplete check sent the scheduler back across HDV.

On 0.1.15.58, the matched sample contained **zero completion queries** across 327 complete frame intervals. A host callback waits for the Vulkan timeline value, publishes completion and signals an interrupt. The guest releases its adapter lock during that wait. Windows still sees the fence in queue order. Watched mappings retain synchronous copyback, and older transports can complete synchronously.

This reduced transport traffic. Cave throughput remained around 22 FPS. The initial 0.1.15.58 build passed 43 targeted tests including write-watch memory, multithreaded queue execution and fence deadlock stress.

#### How the timing was measured

Capture the performance keyword (0x2, level 5) on `AppSandbox.GpuPv.Umd` in the VM and `AppSandbox.GpuPv.Vulkan` on the host alongside guest DXGI presents. Join `Backend.rpc` and `RpcTiming` on client and sequence. Match each `SubmitTiming` event to `GpuTiming` using those fields plus the submission value. Use `GpuClock` to align device timestamps with the host performance counter. Exclude test presents and trim both trace boundaries to complete frame intervals.

The initial 0.1.15.58 capture matched all 8,416 batches in those intervals. The mean interval was 45.63 ms. Host service calls occupied 25.74 ms per frame, including 8.66 ms for descriptor preparation. Vulkan timestamp intervals covered 21.48 ms, overlapping host service calls by 5.68 ms. These are elapsed intervals and include waits. They cannot be added as independent costs. GPU timestamps bracket whole command buffers and do not measure shader occupancy.

### Keep compatible depth draws together and submit ready lists earlier

With the same 0.1.15.58 guest driver, a host worker update raised throughput at the cave exit from **22.13 to 34.36 viewer updates/s**. The viewer advanced from 3545 to 3803 in 11.66 seconds before the update and from 3159 to 3559 in 11.64 seconds afterward. Both runs used DirectX 12 at 1920 × 1080 with VSync and ray tracing off.

The worker previously ended rendering after every draw with read-only depth or stencil access. Repeatedly ending rendering also forced a synchronization point before the next draw. The worker now compares the full access flags between draws. Draws with compatible targets and matching read-only access can continue in the same rendering pass. Different access flags still end the pass. The worker also submits ready command lists without first waiting for the previous batch to leave the pending queue.

| Cave measurement | Initial worker | Updated worker |
|---|---:|---:|
| Mean DXGI interval with viewer sampling | 45.66 ms | 29.64 ms |
| 95th percentile DXGI interval | 51.01 ms | 34.14 ms |
| Matched frame intervals | 327 | 507 |
| Host RPC service time per frame | 25.74 ms | 22.78 ms |
| Vulkan batch intervals per frame | 21.48 ms | 8.13 ms |
| Overlap per frame | 5.68 ms | 4.41 ms |

The largest reduction came from shorter GPU intervals. The recurring 100–200 kB execution requests went from about 14 ms of GPU work per frame to about 1.6 ms. The updated worker recorded about 930 draw or compute entries and 20 draw passes per such request. Both host changes were measured together. Eighteen targeted tests passed, including read-only depth, stencil sampling, barriers, queries and queue synchronization.

A repeat with screenshot sampling disabled measured **34.61 FPS** over 558 successful presents. Median, 95th and 99th percentile intervals were 28.63, 34.08 and 36.73 ms. The trace matched 22,022 of 22,023 Vulkan batches over 519 interior frame intervals. The host serviced game RPCs for 21.94 ms per frame, including 7.73 ms of descriptor preparation. GPU intervals covered 8.10 ms per frame. No ETW events were lost.

#### Transfer costs in the repeat capture

The game's RPC input averaged 571,176 bytes per frame. The worker recorded 42.19 MB of buffer-to-buffer and image-to-image copies per frame, 262,144 bytes of buffer-to-image uploads and zero image-to-buffer readbacks. These copy sizes describe commands executed on the host GPU. They do not measure bytes crossing HDV or physical memory traffic. The counters exclude resolves and internal driver transfers.

The display process issued 522 timestamped batches in the overlapping trace window. Each included one guest image copy and one viewer copy of 16,588,800 bytes each. The display batches averaged 0.068 ms of GPU time and recorded zero image-to-buffer readbacks. The guest keyed texture retains the previous frame for screenshots and recovery. The viewer independently holds its front texture until replacement.

### Reuse validated bindings and unchanged draw state

The worker now keeps the native view with its descriptor, reuses image lookups within a submission and caches exact buffer address and length lookups until the address index changes. For consecutive draws on the same Vulkan pipeline in an open render pass, it skips unchanged bindings and dynamic state. It also avoids repeating vertex format support queries once the pipeline's dynamic attributes are ready.

At the same cave exit, viewer throughput increased from **34.36 to 38.27 updates/s** (2967 → 3414 in 11.68 seconds). The game counter showed 38–39 FPS. With screenshots disabled, guest DXGI measured **36.48 FPS** over 589 successful presents, up from 34.61 FPS. The median interval fell from 28.63 to 26.94 ms and the 95th percentile from 34.08 to 31.79 ms.

Over 546 interior intervals, host service time fell from 21.94 to 20.22 ms per frame. Descriptor preparation fell from 7.73 to 6.94 ms and recording plus setup from 5.06 to 4.54 ms. GPU intervals were similar at 8.10 and 8.03 ms. The game issued 3,318 draw or compute entries per frame versus 3,372 previously, so these are scene comparisons with a small workload variation. Twenty-two targeted vkd3d-proton tests passed. One exploratory root descriptor test skipped itself.

### Overlap Vulkan recording with command list decoding

The worker prepares resources and descriptors for a direct draw list, then lets a background thread record and submit it while the main thread decodes the next list. The main thread joins the preceding job before submitting more work or reading GPU results. Each queue has at most one encoder using its command pool. Lists involving query results, acceleration structure builds or display capture retain their existing ordering.

The stationary cave run reached **41.93 FPS** across 677 successful presents. For a separate viewer sample the sequence advanced from 3006 to 3496 in 11.60 seconds, or 42.24 updates/s. All 28 targeted tests passed.

| Metric | Serial recording | Overlapped recording |
|---|---:|---:|
| DXGI presents/s | 36.48 | 41.93 |
| Median interval | 26.94 ms | 23.63 ms |
| 95th percentile interval | 31.79 ms | 25.55 ms |
| Host service time per frame | 20.22 ms | 17.16 ms |
| Vulkan batch intervals per frame | 8.03 ms | 8.04 ms |
| Draw or compute entries per frame | 3,318 | 3,324 |

The trace matched all 26,349 Vulkan batches in 625 interior intervals. Across the capture, 90.3% of draw or compute entries were in batches submitted on another thread, as measured by comparing the thread IDs on `SubmitTiming` and `RpcTiming`. The GPU intervals stayed nearly constant. The improvement came from overlapping CPU work.

### Reuse RPC storage and overlap Vulkan descriptor updates

The guest UMD now serves RPC frames up to half of the existing 1 MiB arena from contiguous 64 KiB slices. In the earlier 625-frame trace, one large submission per frame exceeded the old quarter-arena limit. Each triggered a separate allocation. Time from entering that RPC to acquiring storage averaged 538 ?s. With driver 0.1.15.59, the same stage took 3?4 ?s and the two traces covering 1,229 interior intervals showed no separate large allocations. Slices remain unavailable until retirement succeeds.

An NVIDIA Nsight Systems capture measured 0.97 ms of Vulkan descriptor updates per frame across 117 intervals. Each batch now owns the descriptor writes and their backing arrays. The encoder submits those writes before recording the commands that consume them, allowing the worker to decode the next list at the same time. Each pipeline layout also stores its descriptor counts so the worker can size pools without recounting every binding on every draw.

| Stationary scene | RPC reuse alone, two runs | With worker changes |
|---|---:|---:|
| DXGI presents/s | 41.20, 40.88 | 44.22 |
| Median interval | 24.00, 24.26 ms | 22.44 ms |
| 95th percentile interval | 26.81, 26.56 ms | 24.41 ms |
| Host service per frame | 17.94, 18.16 ms | 16.38 ms |
| GPU batch time per frame | 8.05, 8.05 ms | 8.06 ms |
| Draw or compute entries per frame | 3,334, 3,333 | 3,386 |

The worker result covers 714 successful presents. GPU timestamps matched 28,166 of 28,167 batches in 662 interior intervals. The regular launcher was used for the performance comparisons. The separate NVIDIA capture was used to identify API costs.

### Reuse buffer lookups and retain fewer duplicate references

The shared address index marks allocations whose ranges overlap no other buffer. The worker reuses a cached match for different offsets only if the requested byte range fits entirely inside such an allocation. Overlapping ranges still use the existing smallest-containing-range and insertion-order rules. The submission keeps a short list of recently retained buffers to avoid repeating atomic reference-count updates. Collisions can add an extra reference but cannot remove one that is needed.

The comparison used the same worker code for recycling CPU draw state after encoding on both runs. Samples attributed to address resolution on the worker's dispatch thread fell from 362 of 3,587 to 259 of 3,589 in five-second CPU captures. The stationary scene improved from **44.42 to 46.56 FPS** across 720 and 753 successful presents. The 95th percentile interval fell from 24.63 to 23.48 ms. Host service dropped from 16.21 to 15.25 ms per frame and GPU intervals changed from 8.14 to 8.06 ms. Draw or compute entries averaged 3,391 and 3,373 per frame. All 28 targeted cases passed, including overlapping bindings, aliasing barriers, sparse buffer lifetime and vertex strides.

### Prepare the next list before joining the recorder

The encoder creates the descriptor pool, allocates sets, assigns the destinations of the prepared writes and updates the sets before recording. While it does this, the decoder can resolve descriptors for the following list. The worker still joins the recorder before accessing the queue, recycling descriptor scratch or deciding which resources need initialization. When sampler capacity could be exhausted, retirement comes first so completed work can release its leases.

With allocation on the recording thread and a join before descriptor preparation, the game produced 46.05 FPS. Moving the join later reached **51.26 FPS** over 829 successful presents. Median and 95th percentile intervals fell from 21.48 and 23.90 ms to 19.31 and 21.52 ms. Host service time fell from 15.41 to 13.21 ms per frame. Vulkan batch time stayed close at 8.05 and 8.09 ms, with 3,383 and 3,377 draw or compute entries per frame.

The new capture covered 32,604 batches in 767 interior intervals, with 32,603 matched GPU timestamps. From the start of descriptor preparation through submission return, the sum of batch intervals exceeded their union by 3.39 ms per frame. These intervals now include time waiting for the preceding encoder. Adding the individual timings together would count overlapping work twice.

## Shadow of the Tomb Raider built-in benchmark

The built-in benchmark uses DirectX 12, 1920×1080, High, TAA, full resolution, VSync off and HDR off. It moves through scenes with very different workloads. FPS from the stationary scene above and the full benchmark measure different workloads.

### Resolve render targets at binding time

The worker now keeps each validated render-target or depth view and its extent when processing OMSetRenderTargets. Draws reuse that information and retain an unchanged texture once per attachment slot in a submission. Staged textures still enter the transfer list for each draw. Format, sample count and residency checks remain on the draw path.

In two 18-second windows in the market scene, dispatch-thread CPU samples in prepareDraw fell from 2,345 to 2,056, excluding stacks that created graphics pipelines. That is approximately 616 to 528 samples per million draw or compute entries. All 32 targeted rendering and depth tests passed.

| Market window | Before | With binding reuse |
|---|---:|---:|
| Present intervals | 605 | 624 |
| Draw or compute entries per frame | 6,290 | 6,238 |
| Mean frame interval | 29.74 ms | 28.76 ms |
| Worker service per frame | 22.36 ms | 21.27 ms |
| GPU time per frame | 9.98 ms | 9.86 ms |
| Worker and GPU overlap per frame | 6.39 ms | 6.27 ms |

The game reported 6,965 frames at 46 FPS and 7,248 frames at 47 FPS. The second run had a warmer pipeline cache and more profiling enabled. The local CPU comparison excludes pipeline creation, but the full-run difference also includes those other effects.

### Use the bound depth format to anticipate pipeline variants

When a pipeline enables depth or stencil without declaring a format, the worker can prepare a variant using the most recently bound depth format. The actual draw still selects its pipeline from the validated attachments. A different format selects a different variant.

Across two full benchmarks with warm native caches, first uses of prepared pipelines rose from 610 to 1,157. Foreground pipeline creations dropped from 655 to 106 and their combined duration dropped from 25.84 to 16.58 ms. Both runs averaged 47 FPS. The timing covers Vulkan pipeline creation. Translation from DXIL to SPIR-V happens earlier and is measured separately.

### Reuse descriptor storage after recording

The worker keeps the CPU vectors for descriptor writes, buffer and image information, and offset data when the recorder finishes a list. It clears the entries before reusing the space for a later list. Each in-flight Vulkan submission still owns its descriptor pool and resources.

The 18-second market windows contained 624 and 633 present intervals. CPU sampling on the dispatch thread found 952 and 897 allocation samples and 699 and 532 free samples. The corresponding windows contained 4.11 and 4.06 million draw or compute entries. All 59 targeted tests passed.

| Market window | Before | With storage reuse |
|---|---:|---:|
| Mean interval | 28.81 ms | 28.38 ms |
| Worker service per frame | 21.87 ms | 20.82 ms |
| Worker service outside game GPU batches | 15.44 ms | 14.48 ms |
| GPU time per frame | 10.09 ms | 9.98 ms |
| Draw or compute entries per frame | 6,586 | 6,421 |

The game reported 7,223 frames at 47 FPS and 7,305 at 48 FPS. The second run included additional timers and slightly fewer draws per frame. The difference in the overall score includes this variation. All 42,780 and 42,608 market batches had matched GPU timestamps. The full guest CPU, host CPU, worker, transport and present traces reported zero lost events.

### Keep translated stages across scene changes

The worker used to evict a translated shader when its cache exceeded 64 MiB or 1,024 entries. Startup alone requested 1,236 distinct stage keys. The worker now uses the same memory-budget calculation as the guest shader cache. The limit is the lesser of one thirty-second of physical memory and one eighth of available memory at initialization. Recently used entries move to the back of a list so eviction no longer scans the entire cache. The budget counts cache entries, not the entire process. Peak accounted cache usage during this run was about 399 MiB.

Both runs used the same installed guest driver, temporary stage lookup timers and full CPU and GPU capture. The start and end of the game benchmark fell inside every capture, with zero lost ETW events. A repeated miss means a miss for a key already observed during startup or the benchmark. The temporary trace identified keys by hash. The production cache compares the full key, including bytecode, root layout, stage linkage and translation options.

| Benchmark capture | Original limits | Memory-based limit |
|---|---:|---:|
| Stage lookups | 37,145 | 37,145 |
| Cache misses | 2,218 | 1,556 |
| Repeated misses | 660 | 0 |
| Graphics pipeline creation RPCs | 18,038 | 18,038 |
| Worker time in those RPCs | 15.60 s | 13.09 s |
| Game-reported frames | 7,305 | 7,586 |
| Game-reported FPS | 48 | 50 |

The largest scene-change gap remained about 1.30 seconds. Its trace showed 7,401 RPCs, including 279 ms of worker time releasing objects. Other differences in game frame time cannot be attributed to the cache alone. All 64 targeted tests passed.

### Release texture views using the owning texture

A texture already indexes its native image views. Releasing the resource now walks the views for its own planes and removes only records for that resource identity. This keeps other handles to shared surfaces valid and leaves the native views alive for in-flight work. Buffer render targets retain their separate cleanup path.

Across seconds 7 through 230 of the guest-correlated worker captures, time in ReleaseObject fell from **4.14 seconds for 16,487 calls to 1.95 seconds for 16,599 calls**. In the longest scene-change pause it fell from 279 to 181 ms. The full pause fell from 1,305 to 1,159 ms. The game reported 7,586 and 7,667 frames, both at 50 FPS.

The second build also removed the temporary cache and batch profiling events. These timing comparisons use the regular worker RPC and guest present events, which had zero losses. The second guest WPR recording lost 27,102 events and was excluded from the comparison. All 52 targeted cases passed, including descriptor lifetime, aliasing, planar video and buffer render targets.

### Group compatible graphics descriptor writes

The worker combines consecutive bindings with matching Vulkan descriptor types and shader stages in one write. The descriptor layout and individual resource checks are unchanged. Metadata, acceleration structures and line expansion retain separate writes.

In the market window from seconds 182 to 200, captures 236 and 238 both included batch timers. Write records per frame fell from 109,706 to 69,314 while dispatches per frame rose from 6,474 to 6,570. For adjacent asynchronous batches of 128 draws, mean descriptor resolution time fell from 109.5 to 100.9 microseconds. Encoder launch through descriptor application fell from 87.1 to 76.1 microseconds. Both captures reported 50 FPS overall. Capture 238 also includes the texture release change. All 67 targeted tests passed.

The 653 market frames in capture 238 averaged 27.52 ms. All 44,582 batches in that window had matching GPU timestamps. Of each frame, 10.05 ms fell inside GPU timestamps and another 2.16 ms had a game submission pending. For 11.82 ms the worker was servicing ExecuteRecordings with no game batch pending or running. That included 5.55 ms decoding commands and setting up draws, 3.04 ms resolving descriptors and 1.75 ms waiting for the encoder. The remaining 3.48 ms was outside worker service with no game batch pending. NVIDIA graphics activity averaged 37.4% over the corresponding host window. All five ETW sessions reported zero lost events.

### Reuse the full RPC arena and cache allocation sizes

In capture 239, the UMD allocated individual shared buffers for RPCs larger than half of the existing 1 MiB arena. Market command lists regularly crossed that threshold. Driver 0.1.15.60 lets the same slice allocator use the whole arena. Requests exceeding capacity still use the individual allocation path. Memory configuration and the retirement protocol are unchanged.

In the market window, using requests that started between the first and last present, 631 submissions in capture 239 and 657 in capture 240 had inputs over 512 KiB and at most 1 MiB. Median RPC entry through frame allocation and header preparation fell from **924.2 to 2.4 microseconds**. Summed over those requests, this stage fell from 0.956 to 0.004 ms per frame.

The shared guest transport now caches successful allocation-size and ray-tracing prebuild queries under the existing size-query budget. It checks the connection and uses the operation, requested alignment, layout mode and exact wire description as the key. From seconds 10 through 222 of each capture, allocation queries sent to the worker fell from 54,585 to 6,579, while placed-buffer creates were 9,712 and 9,713. At the longest scene transition between seconds 85 and 110, allocation queries fell from 2,234 to 768. The gap shortened from 1,220 to 1,005 ms. Other resource operations also changed during that pause.

All 60 targeted cases passed. Both captures covered the full benchmark with no lost ETW events. Capture 240 used the normal worker without the temporary per-batch counters. Market frame time averaged 27.53 and 27.35 ms respectively, with 6,376 and 6,769 dispatches per frame. The game reported 51 and 49 FPS overall. These changes improved allocation latency and reduced round trips. The overall benchmark did not improve.

### Keep the Vulkan worker responsive under load

Capture 241 requests Windows HighQoS for the Vulkan worker process. It leaves affinity, CPU count and VM settings unchanged. In the 40-second market interval beginning 80 seconds after the first major scene transition, the dispatcher ran on performance cores for 81.1% of sampled CPU time, up from 2.1% in capture 240. Other worker threads moved from 2.5% to 70.4%.

Using the first present after the transition as time zero, the interval from +6 to +9 seconds improved from 29.4 to 35.6 FPS. Its 95th percentile frame time fell from 47.6 to 36.1 ms. At +43 to +46 seconds it improved from 26.2 to 31.8 FPS and the 95th percentile fell from 56.7 to 46.8 ms. In the market at +91 to +101 seconds median frame time improved from 27.2 to 25.3 ms, though the 95th percentile rose from 30.6 to 34.0 ms. Worker ExecuteRecordings time there fell from 20.4 to 18.4 ms per frame with 6,751 and 6,584 dispatches respectively. GPU time stayed at 10.1 ms.

All 30 targeted tests passed. All five ETW sessions and NVIDIA GPU metrics covered the benchmark. ETW reported no lost events. These are single runs, and scene content and streaming timing can vary.

### Push graphics descriptors when the layout fits

Capture 242 used VK_KHR_push_descriptor for graphics layouts within the physical device limit. The existing descriptor writes now feed the command buffer directly for those layouts, removing per-set pool allocation, updates and binding. Larger layouts, compute and adapters without the extension keep the existing path.

In the market from +91 to +101 seconds relative to the first present after the major transition, captures 241 and 242 had 6,584 and 6,610 dispatches per frame. The slowest three seconds sampled every 250 ms improved from **36.9 to 39.0 FPS**. Frames over 33.33 ms fell from 20 to 4. The 95th percentile improved from 34.0 to 27.9 ms and the 99th from 37.9 to 32.7 ms. Worker execution time per dispatch fell from 2.80 to 2.68 microseconds. Time in ExecuteRecordings with no game submission pending or running fell from 10.53 to 9.90 ms per frame. GPU time remained near 10.1 ms.

The eight seconds immediately preceding the transition still had 2,120 graphics pipeline creations. Their combined worker time rose from 1,416 to 1,433 ms, and the slowest three seconds dropped from 25.2 to 22.2 FPS. These measurements exclude the transition gap itself. All 86 targeted tests passed. The full benchmark had five lossless ETW sessions and NVIDIA GPU metrics.

### Reuse translated graphics shaders across worker restarts

The worker now persists translated SPIR-V stages using the Windows driver's file handling and a separate per-user Vulkan cache. The existing memory-cache key covers bytecode, graphics stage, root layout, shader options and linked producer outputs. The disk key also incorporates the build-time hashes of the translator, its input definitions and DXC. The loader checks the record digest, sizes and binding operand bounds. The broker supplies the worker with the user's environment so cache files go to that user's local app data.

The same burst of 2,120 graphics pipeline requests before the first major transition was used for each comparison. It begins with the first frame containing the pipeline burst and ends before the transition gap. Time spent by the worker in CreateGraphicsPipeline fell from **1,433 ms in capture 242 to 598 ms in warm capture 244**. The burst's 95th percentile frame time fell from 98.4 to 65.0 ms, its 99th from 220.1 to 102.0 ms, and its longest frame from 262.6 to 108.5 ms. Time spent in frames over 50 ms fell from 2.54 to 1.29 seconds. This comparison includes the effect of the worker environment on the native driver.

First use remains expensive. Cold capture 243 spent 1,823 ms in the same pipeline requests. In its 1,607 ms worst frame, 1,489 dispatcher CPU samples were in native pipeline creation. NVIDIA graphics activity during that frame was 2.1%. The warm run had no ExecuteRecordings call over 30 ms in the burst. All 2,911 cache files recorded after the cold run survived a worker restart unchanged, and there were no further writes during the warm benchmark.

Captures 243 and 244 used the same installed guest driver 0.1.15.60, the same worker binary, 60 passing targeted cases each, five ETW sessions with no lost events and NVIDIA GPU metrics covering the entire benchmark. The market from +91 to +101 seconds contained no graphics pipeline requests in capture 244. Its 39.8 FPS and 32.4 ms 95th percentile frame time are separate from the shader benefit.

### Reuse validated vertex input layouts and reset only active draw state

The worker validates each vertex layout once per graphics pipeline. It keeps the element that supplies each input slot's classification and divisor, together with the slot's required byte extent. Draws still resolve the current buffer address, size and stride. Recycled draws clear their active state and retain storage for arrays overwritten by the next draw.

In the market from +91 to +101 seconds, captures 245 and 247 spent **8.78 and 8.24 ms per frame** decoding commands and preparing draws, with 6,698 and 6,598 draw or compute entries per frame. In the wider +87 to +105 second window, batches of at least 110 entries from the larger recurring submission averaged 127.8 entries on both runs. Their mean decode time dropped from 136.0 to 126.6 microseconds. For the smaller recurring submission, batches of the same size dropped from 159.8 to 145.9 microseconds.

The 95th percentile present interval in the ten-second window fell from 31.8 to 27.8 ms. The 99th percentile rose from 34.4 to 34.8 ms. Waiting for the encoder rose from 2.02 to 2.50 ms per frame and the slowest three seconds stayed close at 39.4 and 39.6 FPS. These are single runs with different temporary diagnostic counters. All 68 targeted cases passed in capture 247. All five ETW sessions reported zero lost events and NVIDIA metrics covered both runs.

### Skip repeat sparse page scans for initialized device memory

The encoder used to walk every mapped page of every referenced sparse resource on every submission. The worker now remembers when all mapped pages use initialized device memory. A successful tile mapping update or copy invalidates that result. Pages backed by host memory continue through staging checks. An allocation awaiting zero fill remains eligible for the full scan until a successful submit clears that requirement.

In the market from +87 to +105 seconds, 849 of 3,459 encoder CPU samples in the smaller recurring submission landed on three lines walking sparse pages in capture 247. In capture 248, the readiness test accounted for 95 of 2,602 samples. For batches of at least 110 draws in that submission, average time between descriptor application and queue submission fell from **208.4 to 127.8 microseconds**, and the wait to join the encoder fell from 51.3 to 12.6 microseconds.

In the +91 to +101 second market window, time spent servicing ExecuteRecordings without GPU work pending or running fell from 9.77 to 8.61 ms per frame. NVIDIA graphics activity rose from 41.7% to 43.7%. The slowest three seconds improved from 39.6 to 41.1 FPS. Frames over 33.33 ms fell from nine to one, and the 99th percentile fell from 34.8 to 31.9 ms. The 95th percentile increased from 27.8 to 30.2 ms. The window had 6,599 and 6,721 draws or dispatches per frame. Both runs used the same temporary counters, five ETW sessions with zero lost events, and NVIDIA metrics throughout.

Of 43 targeted cases, 42 passed. The tier 3 tiled resource case skipped as in the earlier Vulkan baseline.

### Decode another command list while the previous batch is encoding

For eligible direct draws, the worker can continue decoding one more list while the previous encoder is busy. A barrier separates the lists and the decoder resets bindings at the same boundary. The worker still submits in order. It flushes at the next boundary even if encoding is still in progress.

In the market window from +91 to +101 seconds, captures 249 and 251 averaged 6,583 and 6,616 draws or dispatches per frame. Batches per frame fell from 68.0 to 45.7 and time waiting for the encoder fell from 1.79 to 1.09 ms. Worker time per frame fell from 16.20 to 15.26 ms. Time with no game work pending on the GPU during worker execution fell only slightly, from 8.40 to 8.25 ms.

The slowest three seconds improved from **40.4 to 42.4 FPS**. The 99th percentile frame interval fell from 34.2 to 31.0 ms and frames over 33.33 ms fell from seven to zero in the ten-second window. These are single runs. The guest UMD changed from revision 60 to 61 between runs, and capture 251 recorded additional command counters. All 68 targeted cases passed.
