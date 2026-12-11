# Windows HLK results

Tested December 10, 2026.

| Configuration | Value |
|---|---|
| App Sandbox driver | [1a59d1b](https://github.com/jamesstringer90/appsandbox/commit/1a59d1b5a38356b69a2c1d81eb720bea58ccb616) |
| QEMU | [7f70387](https://github.com/jamesstringer90/asb-qemu/commit/7f70387525ea2adf1058142812eb055ad5db373e) |
| Mesa | [a082619](https://github.com/jamesstringer90/asb-mesa/commit/a0826191678c62200915f421bc752305467b7c63) |
| Host | MacBook Pro, Apple M5 Max, macOS 27.2.1 (26B131) |
| Guest | Windows 11 ARM64 26H2 (26300.10248) |
| VM | 10 vCPUs, 16 GiB RAM, 8 GiB dedicated GPU memory |
| Adapter | App Sandbox Metal GPU |
| Display | 1920 × 1080, SDR |

The release-tag build was qualified on 1,330 of the 1,398 graphics cases. The earlier complete qualification on the same driver and QEMU source revision, before rebuilding the published QEMU tag, is identified below. A redundant repeat was stopped after the host GPU worker exited; results from that disconnected run are excluded.

## D3D12 graphics

**Published-tag build: 1,330 of 1,398 cases rerun.** 1,081 passed (including 15 device-only and 2 second-attempt passes), 87 failed, 162 skipped; 68 were not rerun. The initial run produced 1,079 passes, 89 failures and 162 skips. Both newly failing atomic cases passed independently on their second attempt without native GPU faults.

**Earlier full same-source qualification ([126ed02](https://github.com/jamesstringer90/appsandbox/commit/126ed02375673096bc67c797e95500545d3b8b8a)):** 1,144 of 1,398 (81.83%) passed, 91 (6.51%) failed and 163 (11.66%) skipped. The 68 not rerun are marked individually with their earlier results.

| Test | Result |
|---|---|
| `D3DConf_12_0_RTVPFromVSDS::RenderToArray` | Passed |
| `D3DConf_12_0_ConsRas#metadataSet0::IHVBringUpTest` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTier1` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTier2` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTopLeftRule` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::InnerCoverageConformance` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::PostSnapDegenerateTest` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::PostSnapDegenerateCullBackfaceTest` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::PixelBoundaryPostSnapDegenerateTest` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::SVCoverageTIRTest` | Skipped |
| `D3DConf_12_0_ConsRas#metadataSet0::SVCoverageMSAATest` | Skipped |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421000000000000010000000` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421000000010000000000020` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000000100012` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000010100011` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000010100013` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000000000010000020` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000010000000000000` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000010000010000010` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100000000000100013` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100010000000100011` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100010000010100012` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421000000000000010000000` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421000000010000000000020` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000000100012` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000010100011` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000010100013` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000000000010000020` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000010000000000000` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000010000010000010` | Passed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100000000000100013` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100010000000100011` | Failed |
| `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100010000010100012` | Failed |
| `D3DConf_12_0_CountersAndQueries::MultiUAVCounterResourceTest` | Passed |
| `D3DConf_12_0_CountersAndQueries::DynamicIndexUAVWithCounterTest` | Passed |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet0` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet1` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet2` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet3` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet4` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet5` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet6` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet7` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet8` | Skipped |
| `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet9` | Skipped |
| `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet0` | Passed |
| `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet1` | Passed |
| `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet2` | Passed |
| `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet0` | Passed |
| `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet1` | Passed |
| `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet2` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet0` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet1` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet2` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet3` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet4` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet5` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet6` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet7` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet8` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet9` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet10` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet11` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet12` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet13` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet14` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet15` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet16` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet17` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet18` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet19` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet20` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet21` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet22` | Passed |
| `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet23` | Passed |
| `D3DConf_12_0_Multiengine::SimultaneousAccessResource` | Passed |
| `D3DConf_12_0_oStencilRef#metadataSet0::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#0::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#1::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#2::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#3::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#4::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#5::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#6::ConformanceTest` | Passed |
| `D3DConf_12_0_ROV#metadataSet0#7::ConformanceTest` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#0` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#1` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#2` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#3` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#4` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#5` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#6` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#7` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#8` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#9` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#10` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#11` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#12` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#13` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#14` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#15` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#16` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::AllOrNothingSubsetConformance` | Passed |
| `D3DConf_12_0_TypedUAVLoad#metadataSet0::Revised999E5UAVTest` | Passed |
| `D3DConf_12_0_Binding::StressBind` | Passed |
| `D3DConf_12_0_Bundle::CommandListDestructionTest` | Passed |
| `D3DConf_12_0_Bundle::CommandListDestructionTestVM` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#0#0` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#0#1` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#0#2` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#0#3` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#1#0` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#1#1` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#1#2` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#1#3` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#2#0` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#2#1` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#2#2` | Passed |
| `D3DConf_12_0_Bundle::BundlePsoTest#2#3` | Passed |
| `D3DConf_12_0_Bundle::BundleDispatchTest` | Passed |
| `D3DConf_12_0_Bundle::BundleRootSignatureSwitchTest` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#0` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#1` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#2` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#3` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#4` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#5` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#6` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#7` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#8` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#9` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#10` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#11` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#12` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#13` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#14` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#15` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#16` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#17` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#18` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#19` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#20` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#21` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#22` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#23` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#24` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#25` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#26` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#27` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#28` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#29` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#30` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#31` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#32` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#33` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#34` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#35` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#36` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#37` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#38` | Passed |
| `D3DConf_12_0_Bundle::BundleInputLayoutTest#39` | Passed |
| `D3DConf_12_0_Bundle::BundleDescriptorTableTest` | Passed |
| `D3DConf_12_0_Bundle::BundleRootConstantInheritanceTest` | Passed |
| `D3DConf_12_0_Bundle::BundleImmediateConstantBufferTest` | Passed |
| `D3DConf_12_0_Bundle::BundleResubmitTest` | Passed |
| `D3DConf_12_0_Bundle::BundleResetTest` | Passed |
| `D3DConf_12_0_Bundle::DCLResubmitTest` | Passed |
| `D3DConf_12_0_Bundle::BundleBlendFactorTest` | Passed |
| `D3DConf_12_0_Bundle::BundleStencilReferenceTest` | Passed |
| `D3DConf_12_0_DirectCommandList::SetViewportsTest` | Passed |
| `D3DConf_12_0_DirectCommandList::SetViewportsTestVM` | Passed |
| `D3DConf_12_0_DirectCommandList::SetBlendFactorTest#0` | Passed |
| `D3DConf_12_0_DirectCommandList::SetBlendFactorTest#1` | Passed |
| `D3DConf_12_0_DirectCommandList::SetStencilReferenceTest` | Passed |
| `D3DConf_12_0_DirectCommandList::SetScissorsTest` | Passed |
| `D3DConf_12_0_DirectCommandList::LongCommandListsExecutionTest#0` | Passed |
| `D3DConf_12_0_DirectCommandList::CommandAllocatorResetTest#0` | Passed |
| `D3DConf_12_0_DirectCommandList::CommandAllocatorResetTestVM#0` | Passed |
| `D3DConf_12_0_DirectCommandList::DirectCommandListResetTest` | Passed |
| `D3DConf_12_0_DirectCommandList::NullPSOGraphicsTest` | Passed |
| `D3DConf_12_0_DirectCommandList::NullPSOComputeTest` | Passed |
| `D3DConf_12_0_DirectCommandList::ExtendedCommandInfo` | Passed |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet0` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet1` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet2` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet3` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet4` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet5` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet6` | Skipped |
| `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet7` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet0` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet1` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet2` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet3` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet4` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet5` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet6` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet7` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet8` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet9` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet10` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet11` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet12` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet13` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet14` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet15` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet16` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet17` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet18` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet19` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet20` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet21` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet22` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet23` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet24` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet25` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet26` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet27` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet28` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet29` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet30` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet31` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet0` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet1` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet2` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet3` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet4` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet5` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet6` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet7` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet8` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet9` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet10` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet11` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet12` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet13` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet14` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet15` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet0` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet1` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet2` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet3` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet4` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet5` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet6` | Skipped |
| `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet7` | Skipped |
| `D3DConf_12_0_EnhancedBarriers::BasicBufferBarriers` | Passed |
| `D3DConf_12_0_EnhancedBarriers::BasicTextureBarriers` | Passed |
| `D3DConf_12_0_EnhancedBarriers::BasicGlobalBarriers` | Passed |
| `D3DConf_12_0_EnhancedBarriers::AliasingWithDataSharing` | Passed |
| `D3DConf_12_0_EnhancedBarriers::AliasingWithDiscard` | Passed |
| `D3DConf_12_0_EnhancedBarriers::SelfCopy` | Passed |
| `D3DConf_12_0_EnhancedBarriers::ConcurrentReadWriteTexture` | Passed |
| `D3DConf_12_0_EnhancedBarriers::ConcurrentReadWriteBuffer` | Passed |
| `D3DConf_12_0_EnhancedBarriers::QueueSpecificLayouts` | Passed |
| `D3DConf_12_0_EnhancedBarriers::CommonTextureUAVAccessNoBarrier` | Passed |
| `D3DConf_12_0_EnhancedBarriers::BarrierSubresources` | Passed |
| `D3DConf_12_0_EnhancedBarriers::UndefinedLayoutBefore` | Passed |
| `D3DConf_12_GPUUploadHeaps::BufferUploadAndReadback` | Skipped |
| `D3DConf_12_GPUUploadHeaps::TextureUploadAndReadback` | Skipped |
| `D3DConf_12_GPUUploadHeaps::BasicGPUUploadHeapUse` | Skipped |
| `D3DConf_12_HeapTests::SrvToUavCopyTest` | Skipped |
| `D3DConf_12_HeapTests::SrvToUavCopyTestWithCustomHeaps` | Skipped |
| `D3DConf_12_HeapTests::CustomHeapsPlacementTest` | Skipped |
| `D3DConf_12_HeapTests::CustomBufferResourceVATest` | Skipped |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#ArgumentBufferOffset > 0` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#CommandCount > MaxCommandCount` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#0 Commands` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#CPU-specified CommandCount` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTest#Predicated Rendering` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Upload Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Default Buffers (Shared)` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Custom (Readback) Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#ArgumentBufferOffset > 0` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#CommandCount > MaxCommandCount` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#0 Commands` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#CPU-specified CommandCount` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#Predicated Rendering` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawBundleTest#1 Draw from a Bundle` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawBundleTest#1 DrawIndexed from a Bundle` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Basic Dispatch` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Dispatch Bundle` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Predicated Dispatch` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#3` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#4` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#5` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#6` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#7` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Basic Dispatch on Compute Queue` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#9` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#10` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#11` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#12` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#13` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Dispatch on Compute Queue with Committed Default Buffers` | Passed |
| `D3DConf_12_0_IndirectDraw::IndirectDrawStressTest` | Passed |
| `D3DConf_12_0_IndirectDraw::ExtendedCommandInfo` | Passed |
| `D3DConf_12_0_IndirectDraw::IncrementingConstant` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingTest#0` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingTest#1` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::GenericProgramMultiThreadedRecordingTest#0` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::GenericProgramMultiThreadedRecordingTest#1` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#0` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#1` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#2` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#3` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#0` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#1` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#2` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#0` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#1` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#2` | Passed |
| `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedCreateRecordExecuteTest` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet0` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet1` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet2` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet3` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet4` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet5` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test1D` | Passed |
| `D3DConf_12_0_MismatchedRenderTargetDimensions::Test3D` | Passed |
| `D3DConf_12_0_ReservedResource::UpdateMappingTest` | Passed |
| `D3DConf_12_0_ReservedResource::CopyMappingTest` | Passed |
| `D3DConf_12_0_ReservedResource::CopyTilesTest#0` | Passed |
| `D3DConf_12_0_ReservedResource::CopyTilesTest#1` | Passed |
| `D3DConf_12_0_ReservedResource::Tier4Test` | Skipped |
| `D3DConf_12_0_ReservedResource::Tier4ShaderAccessTest` | Skipped |
| `D3DConf_12_0_ResourceBarrier::ResourceBarrierBufferPermutationTest` | Passed |
| `D3DConf_12_0_ResourceBarrier::ResourceBarrierPermutationTest` | Passed |
| `D3DConf_12_0_ResourceBarrier::ResourceBarrierBatchTest` | Passed |
| `D3DConf_12_0_ResourceBarrier::ResourceBarrierDepthPermutationTest` | Passed |
| `D3DConf_12_0_ResourceBarrier::ResourceSerialization#metadataSet0` | Passed |
| `D3DConf_12_0_ResourceBarrier::ResourceSerialization#metadataSet1` | Passed |
| `D3DConf_12_0_ResourceBarrierDepthStencil::DepthReadStencilWrite` | Passed |
| `D3DConf_12_0_ResourceBarrierDepthStencil::DepthWriteStencilRead` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTest#0` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTest#1` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTestVM#0` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTestVM#1` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIDepthStencilTest` | Passed |
| `D3DConf_12_0_ResourceBinding::BasicAPIStreamOutTest` | Passed |
| `D3DConf_12_0_ResourceBinding::GenericProgramBasicAPIStreamOutTest` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000000000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000000011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000020001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000020010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000010010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000020010` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000020011` | Failed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000000001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000020000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000020011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000000010` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010000` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010001` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010011` | Passed |
| `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000020001` | Failed |
| `D3DConf_12_0_ResourceBinding::OutOfOrderOverlappingTest#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorSimpleNSVtoSVTest#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorTest#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#1` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#2` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#3` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#1` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#2` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#3` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#1` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#2` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#3` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#0` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#1` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#2` | Passed |
| `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#3` | Passed |
| `D3DConf_12_0_ResourceBinding::ShaderResourceVisibilityTest` | Passed |
| `D3DConf_12_0_ResourceBinding::NullDescriptorTest#0` | Passed |
| `D3DConf_12_0_ResourceBinding::NullDescriptorTestCompute#0` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#1` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#2` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#3` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#1` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#2` | Passed |
| `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#3` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM50Test#0` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxSamplerDescriptorHeapSizeSM50Test#0` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxSamplerDescriptorHeapSizeSM51Test#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#3` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#0` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#1` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#2` | Passed |
| `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#3` | Passed |
| `D3DConf_12_0_ResourceBinding::DegenerateRootSignatureTest` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM51Test#0` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM51Test#1` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxBindTestTier1#metadataSet0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxBindTestTier1#metadataSet0#1` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxBindTestTier2#metadataSet0#0` | Passed |
| `D3DConf_12_0_ResourceBinding::MaxBindTestTier3#metadataSet0#0` | Failed (GPU fault) |
| `D3DConf_12_0_ResourceBinding::ClearGraphicsRootArguments` | Passed |
| `D3DConf_12_0_ResourceBinding::ClearComputeRootArguments` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#2` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#3` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#4` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#5` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#6` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#7` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#8` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#9` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#10` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#11` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#12` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#13` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#14` | Passed |
| `D3DConf_12_0_ResourceClear::ClearColorTest#15` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#1#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#0#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#0#1` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#1#0` | Passed |
| `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#1#1` | Passed |
| `D3DConf_12_0_ResourceCopy::DepthCopyTest` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#0` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#1` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#2` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#3` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#4` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTestMultiQueue#0` | Passed |
| `D3DConf_12_0_ResourceCopy::LargeResourceCopyTestMultiQueueWithCompute#0` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#0` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#1` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#2` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#3` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#4` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#5` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#6` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#7` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#8` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#0` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#1` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#2` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#3` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#4` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#5` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#6` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#7` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#8` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#0` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#1` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#2` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#3` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#4` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#5` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#6` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#7` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#8` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#9` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#10` | Skipped |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferMisc#0` | Passed |
| `D3DConf_12_0_ResourceCopy::AtomicCopyBufferMisc#1` | Skipped |
| `D3DConf_12_0_ResourceHeap::PlacedViewsTest#0` | Passed |
| `D3DConf_12_0_ResourceHeap::PlacedViewsTest#1` | Passed |
| `D3DConf_12_0_ResourceHeap::PlacedViewsTest#2` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4210000000000000000000001` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4210000000000000000000101` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000110` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000120` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000130` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000100000101000111` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4310000000100000100000000` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000001000120` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000101000130` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000101000131` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000100000001000110` | Failed |
| `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000100000101000121` | Failed |
| `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#0` | Passed |
| `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#1` | Passed |
| `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#2` | Passed |
| `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#3` | Skipped |
| `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#4` | Passed |
| `D3DConf_12_0_ResourceHeap::MultiHeapsResidencyTest` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#0` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#1` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#2` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#0` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#1` | Passed |
| `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#2` | Passed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421000000010000000000000` | Passed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421000000010000010000020` | Failed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421100100010000000100012` | Failed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421100100010000010100011` | Failed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000000000010` | Passed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000000000020` | Failed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000010000000` | Passed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431100100010000000100011` | Failed |
| `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431100100010000010100012` | Failed |
| `D3DConf_12_0_ResourceMap::StandardSwizzleTest` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000000300000000000023000010001001200000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000000300000000000023000011001001100000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000001300000000000021000010001001300000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000001300000000000021001010001001000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000020000001000001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000020001001001000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000022001000001000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000023000000001001000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000001300000000000022001001001002000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000000001300000000000020001001000001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000010000300000000000022000000001002000000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000010000300000000000023000000001000000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100000000300000000000023001011001001300000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100010000300000000000021001010001001100000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100010001300000000000021001011001001200000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010000300000000000020000000000000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010000300000000000022000000001001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010001300000000000022001001001002000000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100000001300000000000021000011001001300000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100000001300000000000023000011001001200000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100010001300000000000023000010001001100000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000000300000000000023000010001001200000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000000300000000000023000011001001100000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000001300000000000021000010001001300000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000001300000000000021001010001001000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000020000001000001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000020001001001000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000022001000001000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000023000000001001000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000001300000000000022001001001002000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000000001300000000000020001001000001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000010000300000000000022000000001002000000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000010000300000000000023000000001000000000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100000000300000000000023001011001001300000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100010000300000000000021001010001001100000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100010001300000000000021001011001001200000` | Skipped |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010000300000000000020000000000000000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010000300000000000022000000001001000000` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010001300000000000022001001001002000000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100000001300000000000021000011001001300000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100000001300000000000023000011001001200000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100010001300000000000023000010001001100000` | Failed |
| `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersLimitStress` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::IndexBufferFormatAndStripCut` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::NullIBVBSOV` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::SRVSwizzle` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional::RelaxedCasting` | Passed |
| `D3DConf_12_0_ResourceBindingAdditional_Internal::SystemReservedRootSignatureSpace` | Failed |
| `D3DConf_12_0_Residency::MiscResidencyTest` | Passed |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#0` | Failed |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#1` | Failed |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#2` | Failed |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#3` | Failed |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#4` | Skipped |
| `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#5` | Skipped |
| `D3DConf_12_RelaxedFormatCasting::FormatListCasting` | Passed |
| `D3DConf_12_CrossDimensionCopy::Copy3Dto2D` | Passed |
| `D3DConf_12_CrossDimensionCopy::Copy3Dto1D` | Passed |
| `D3DConf_12_CrossDimensionCopy::Copy2Dto1D` | Passed |
| `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutRowPitchAlignment` | Passed |
| `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutOffsetAlignment` | Passed |
| `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutRowPitchAndOffsetAlignment` | Passed |
| `D3DConf_12_SampleNonNormalized::SampleNonNormalizedDynamic` | Passed |
| `D3DConf_12_SampleNonNormalized::SampleNonNormalizedStatic` | Passed |
| `D3DConf_12_0_TimingData::RedBlue` | Failed |
| `D3DConf_12_0_TimingData::SimpleETWCheck` | Failed |
| `D3DConf_12_0_TimingData::HistoryBufferFormat` | Failed |
| `D3DConf_12_0_TimingData::BundleMarkersEnabled` | Failed |
| `D3DConf_12_0_TimingData::BundleMarkersDisabled` | Failed |
| `D3DConf_12_0_TimingData::TimestampRange` | Failed |
| `D3DConf_12_0_TimingData::BundleRundownDisabled` | Failed |
| `D3DConf_12_0_TimingData::CopyTimestamps` | Failed |
| `D3DConf_12_0_TimingData::ComputeTimestamps` | Failed |
| `D3DConf_12_0_TimingData::AsyncTiming` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::SignalFenceFromCommandQueueTest` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::SignalFenceDirectlyTest` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#0` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#1` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#2` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#0` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#1` | Passed |
| `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#2` | Passed |
| `D3DConf_12_1_AllocationInfo::ConformanceTest` | Failed |
| `D3DConf_12_1_PSOdedupe::ConformanceTest` | Passed |
| `DxilConfTest::BasicComputeTest` | Passed (device only) |
| `DxilConfTest::BasicTriangleTest` | Passed (device only) |
| `DxilConfTest::BasicTriangleOpTest` | Passed (device only) |
| `DxilConfTest::BasicTriangleOpTestHalf` | Passed (device only) |
| `DxilConfTest::WaveIntrinsicsTest` | Passed (device only) |
| `DxilConfTest::WaveIntrinsicsDDITest` | Passed (device only) |
| `DxilConfTest::OutOfBoundsTest` | Passed |
| `DxilConfTest::SaturateTest` | Passed |
| `DxilConfTest::SignTest` | Passed |
| `DxilConfTest::Int64Test` | Passed |
| `DxilConfTest::LifetimeIntrinsicTest` | Passed |
| `DxilConfTest::WaveIntrinsicsInPSTest` | Passed |
| `DxilConfTest::PartialDerivTest` | Passed |
| `DxilConfTest::BasicShaderModel61` | Passed |
| `DxilConfTest::BasicShaderModel63` | Passed |
| `DxilConfTest::BarycentricsTest` | Passed |
| `DxilConfTest::ComputeRawBufferLdStI32` | Passed |
| `DxilConfTest::ComputeRawBufferLdStFloat` | Passed |
| `DxilConfTest::ComputeRawBufferLdStI64` | Passed |
| `DxilConfTest::ComputeRawBufferLdStDouble` | Passed |
| `DxilConfTest::ComputeRawBufferLdStI16` | Passed |
| `DxilConfTest::ComputeRawBufferLdStHalf` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStI32` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStFloat` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStI64` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStDouble` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStI16` | Passed |
| `DxilConfTest::GraphicsRawBufferLdStHalf` | Passed |
| `DxilConfTest::QuadReadTest` | Passed |
| `DxilConfTest::AtomicsTest` | Passed |
| `DxilConfTest::PackUnpackTest#PackUnpack` | Passed |
| `DxilConfTest::DerivativesTest` | Passed |
| `DxilConfTest::ComputeSampleTest` | Passed |
| `DxilConfTest::SignatureResourcesTest` | Passed |
| `DxilConfTest::DynamicResourcesTest` | Passed |
| `DxilConfTest::WaveSizeTest` | Passed |
| `DxilConfTest::WaveSizeRangeTest` | Passed |
| `DxilConfTest::Atomics64Test` | Passed (second attempt; initial GPU fault) |
| `DxilConfTest::AtomicsTyped64Test` | Passed (second attempt; initial GPU fault) |
| `DxilConfTest::AtomicsShared64Test` | Passed |
| `DxilConfTest::AtomicsFloatTest` | Passed |
| `DxilConfTest::AtomicsRawHeap64Test` | Passed |
| `DxilConfTest::HelperLaneTest` | Passed |
| `DxilConfTest::HelperLaneTestWave` | Passed |
| `DxilConfTest::DynamicResourcesDynamicIndexingTest` | Passed |
| `DxilConfTest::QuadAnyAll` | Passed |
| `DxilConfTest::ATOProgOffset` | Passed |
| `DxilConfTest::ATOSampleCmpLevelTest` | Passed |
| `DxilConfTest::ATOWriteMSAATest` | Passed |
| `DxilConfTest::ATORawGather` | Passed |
| `DxilConfTest::IsNormalTest` | Skipped |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveSum` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAllEqual` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAnyTrue` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveMax` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveMin` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAllTrue` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveCountBits` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUMax` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitOr` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitAnd` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUMin` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUSum` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitXor` | Passed |
| `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixSum` | Passed |
| `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixCountBits` | Passed |
| `DxilConfTest::WaveIntrinsicsPrefixUintTest#WavePrefixUSum` | Passed |
| `DxilConfTest::WaveIntrinsicsPrefixUintTest#WavePrefixUProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitXor` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixCountBits` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixSum` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitAnd` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitOr` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitAnd` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitOr` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUSum` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUProduct` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitXor` | Passed |
| `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUCountBits` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Htan` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Atan` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Tan` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Round_ni` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Round_ne` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Round_z` | Passed |
| `DxilConfTest::UnaryFloatOpTest#IsInf` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Exp` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Frc` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Asin` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Log` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Sqrt` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Hcos` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Acos` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Round_pi` | Passed |
| `DxilConfTest::UnaryFloatOpTest#IsFinite` | Passed |
| `DxilConfTest::UnaryFloatOpTest#IsNaN` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Hsin` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Sin` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Rsqrt` | Passed |
| `DxilConfTest::UnaryFloatOpTest#Cos` | Passed |
| `DxilConfTest::UnaryFloatOpTest#FAbs` | Passed |
| `DxilConfTest::BinaryFloatOpTest#FMul` | Passed |
| `DxilConfTest::BinaryFloatOpTest#FAdd` | Passed |
| `DxilConfTest::BinaryFloatOpTest#FDiv` | Passed |
| `DxilConfTest::BinaryFloatOpTest#FMin` | Passed |
| `DxilConfTest::BinaryFloatOpTest#FSub` | Passed |
| `DxilConfTest::TertiaryFloatOpTest#FMad` | Passed |
| `DxilConfTest::UnaryHalfOpTest#Round_neHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#TanHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#Round_piHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#AtanHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#AcosHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#Round_niHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#SinHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#HsinHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#HcosHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#Round_zHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#FrcHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#FAbsHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#AsinHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#CosHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#HtanHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#RsqrtHalf` | Passed |
| `DxilConfTest::UnaryHalfOpTest#SqrtHalf` | Passed |
| `DxilConfTest::IsSpecialFloatHalfOpTest#IsInfHalf` | Skipped |
| `DxilConfTest::IsSpecialFloatHalfOpTest#IsFiniteHalf` | Skipped |
| `DxilConfTest::IsSpecialFloatHalfOpTest#IsNaNHalf` | Skipped |
| `DxilConfTest::BinaryHalfOpTest#FDivHalf` | Passed |
| `DxilConfTest::BinaryHalfOpTest#FMinHalf` | Passed |
| `DxilConfTest::BinaryHalfOpTest#FMulHalf` | Passed |
| `DxilConfTest::BinaryHalfOpTest#FAddHalf` | Passed |
| `DxilConfTest::BinaryHalfOpTest#FSubHalf` | Passed |
| `DxilConfTest::TertiaryHalfOpTest#FMadHalf` | Passed |
| `DxilConfTest::CBufferTestHalf` | Passed |
| `DxilConfTest::UnaryIntOpTest#FirstbitLo` | Passed |
| `DxilConfTest::UnaryIntOpTest#FirstbitSHi` | Passed |
| `DxilConfTest::UnaryIntOpTest#Countbits` | Passed |
| `DxilConfTest::UnaryIntOpTest#Bfrev` | Passed |
| `DxilConfTest::BinaryIntOpTest#IMul` | Passed |
| `DxilConfTest::BinaryIntOpTest#Shl` | Passed |
| `DxilConfTest::BinaryIntOpTest#Or` | Passed |
| `DxilConfTest::BinaryIntOpTest#LShr` | Passed |
| `DxilConfTest::BinaryIntOpTest#ISub` | Passed |
| `DxilConfTest::BinaryIntOpTest#IDiv` | Passed |
| `DxilConfTest::BinaryIntOpTest#IAdd` | Passed |
| `DxilConfTest::BinaryIntOpTest#And` | Passed |
| `DxilConfTest::BinaryIntOpTest#IMin` | Passed |
| `DxilConfTest::BinaryIntOpTest#IMax` | Passed |
| `DxilConfTest::BinaryIntOpTest#Xor` | Passed |
| `DxilConfTest::TertiaryIntOpTest#IMad` | Passed |
| `DxilConfTest::UnaryUintOpTest#FirstbitHi` | Passed |
| `DxilConfTest::BinaryUintOpTest#USub` | Passed |
| `DxilConfTest::BinaryUintOpTest#UMul` | Passed |
| `DxilConfTest::BinaryUintOpTest#UAddc` | Passed |
| `DxilConfTest::BinaryUintOpTest#UMin` | Passed |
| `DxilConfTest::BinaryUintOpTest#UMax` | Passed |
| `DxilConfTest::BinaryUintOpTest#UAdd` | Passed |
| `DxilConfTest::BinaryUintOpTest#UDiv` | Passed |
| `DxilConfTest::TertiaryUintOpTest#UMad` | Passed |
| `DxilConfTest::UnaryInt16OpTest#BfrevBit16` | Passed |
| `DxilConfTest::UnaryInt16OpTest#FirstbitSHiBit16` | Passed |
| `DxilConfTest::UnaryInt16OpTest#FirstbitLoBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#XorBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#AndBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#UMulBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#IMaxBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#USubBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#IMinBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#UAddBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#ShlBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#LShrBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#ISubBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#IAddBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#IMulBit16` | Passed |
| `DxilConfTest::BinaryInt16OpTest#OrBit16` | Passed |
| `DxilConfTest::TertiaryInt16OpTest#IMadBit16` | Passed |
| `DxilConfTest::UnaryUint16OpTest#FirstbitHiBit16` | Passed |
| `DxilConfTest::BinaryUint16OpTest#UMaxBit16` | Passed |
| `DxilConfTest::BinaryUint16OpTest#UMinBit16` | Passed |
| `DxilConfTest::TertiaryUint16OpTest#UMadBit16` | Passed |
| `DxilConfTest::DotTest#Dot` | Passed |
| `DxilConfTest::Dot2AddHalfTest#Dot2AddHalf` | Passed |
| `DxilConfTest::Dot4AddI8PackedTest#Dot4AddI8Packed` | Passed |
| `DxilConfTest::Dot4AddU8PackedTest#Dot4AddU8Packed` | Passed |
| `DxilConfTest::Msad4Test#Bfi` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormFTZ` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormAny` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormAny` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormAny` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormFTZ` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormFTZ` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormPreserve` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormFTZ` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormPreserve` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormAny` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormPreserve` | Passed |
| `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormPreserve` | Passed |
| `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormPreserve` | Passed |
| `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormAny` | Passed |
| `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormFTZ` | Passed |
| `D3DConf_12_0_ShaderDisassembly::SimpleGraphicsPSO` | Passed |
| `D3DConf_12_0_ShaderDisassembly::FullPipelineGraphicsPSO` | Passed |
| `D3DConf_12_0_ShaderDisassembly::ComputePSO` | Passed |
| `D3DConf_12_0_ShaderCache::D3D11AndD3D12MatchSupport` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTLimitedWrites` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTBundle` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTNoDB` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTNoDBRange01` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTRangeMinMax` | Passed |
| `D3DConf_12_0_DepthBoundsTest::TestDBTInvertedRange` | Passed |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet0` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet1` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet2` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet3` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet4` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet5` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet6` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet7` | Skipped |
| `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet8` | Skipped |
| `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet0` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet1` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet2` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2` | Skipped |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet0` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet1` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet2` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2_UAV#metadataSet0` | Skipped |
| `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2_UAV#metadataSet1` | Skipped |
| `D3DConf_12_0_ProgrammableMSAA::TestResourceCopy` | Passed |
| `D3DConf_12_0_ProgrammableMSAA::TestDecompress` | Passed |
| `D3DConf_12_0_CopyQueueTimestamps::SingleCommandListTimestamps#metadataSet0` | Passed |
| `D3DConf_12_0_CopyQueueTimestamps::SingleCommandListTimestamps#metadataSet1` | Passed |
| `D3DConf_12_0_CopyQueueTimestamps::CrossCommandListTimestamps` | Passed |
| `D3DConf_12_LatestUMDVersions::ConformanceTest` | Passed (device only) |
| `D3DConf_12_LatestUMDVersions::ConsistentWDDM2_4Support` | Passed |
| `D3DConf_12_LatestUMDVersions::ConsistentWDDM2_7Support` | Passed |
| `D3DConf_12_MCDM::ConsistentSupport` | Skipped |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet0` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet1` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet2` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet3` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet4` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet5` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet6` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet7` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet8` | Passed |
| `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet9` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet0` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet1` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet2` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet3` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet4` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet5` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet6` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet7` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet8` | Passed |
| `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet9` | Passed |
| `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#AYUV_YCBCR_FULL_G22_LEFT_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709` | Skipped |
| `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_AYUV_YCBCR_FULL_G22_LEFT_P709` | Skipped |
| `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709` | Skipped |
| `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#EDGE_CASES_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_AYUV_YCBCR_FULL_G22_LEFT_P709` | Skipped |
| `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#EDGE_CASES_AYUV_YCBCR_FULL_G22_LEFT_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709` | Skipped |
| `D3DConf_12_4_ContentProtection::Share12to11` | Skipped |
| `D3DConf_12_4_ContentProtection::Share12to12` | Skipped |
| `D3DConf_12_4_ContentProtection::Share11To12` | Skipped |
| `D3DConf_12_4_ContentProtection::ShareDisplayable12To11` | Skipped |
| `D3DConf_12_4_ContentProtection::VPBlitDisplayable11And12Interop` | Skipped |
| `D3DConf_12_5_RenderPass::BeginningAccessDiscard_NoTDR` | Passed |
| `D3DConf_12_5_RenderPass::BeginningAccessClear` | Passed |
| `D3DConf_12_5_RenderPass::EndingAccessResolve` | Passed |
| `D3DConf_12_5_RenderPass::IntraRenderPassSetDescriptorHeaps` | Passed |
| `D3DConf_12_5_RenderPass::IntraCommandListSuspendResume` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListSuspendResume` | Passed |
| `D3DConf_12_5_RenderPass::ResolveSubresourceRegionCompatibility` | Passed |
| `D3DConf_12_5_RenderPass::PreserveLocalSRV` | Passed |
| `D3DConf_12_5_RenderPass::PreserveLocalUAV` | Passed |
| `D3DConf_12_5_RenderPass::PreserveLocalRender` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalRender` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalSRV` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalUAV` | Passed |
| `D3DConf_12_5_RenderPass::AdditionalWidthHeight` | Passed |
| `D3DConf_12_5_RenderPass::DSVReadOnly` | Passed |
| `D3DConf_12_5_RenderPass::MSAALocalPreserveSRV` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListAdditionalWidthHeight` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListDSVReadOnly` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListMSAALocalPreserveSRV` | Passed |
| `D3DConf_12_5_RenderPass::SurfaceFlowTest` | Passed |
| `D3DConf_12_5_RenderPass::InterCommandListSurfaceFlowTest` | Passed |
| `D3DConf_12_InvertedViewports::InvertedHeight` | Passed |
| `D3DConf_12_InvertedViewports::InvertedDepth` | Passed |
| `D3DConf_12_InvertedViewports::InvertedDepth2` | Passed |
| `D3DConf_12_Blend::AlphaBlendFactor` | Passed |
| `D3DConf_12_UnrestrictedVertexAlignment::UnalignedVertexBuffer` | Passed |
| `D3DConf_12_Stencil::FrontAndBackStencil` | Passed |
| `D3DConf_12_DDI0097::TriangleFan` | Passed |
| `D3DConf_12_DynamicDepthBias::SingleDynamic` | Passed |
| `D3DConf_12_DynamicDepthBias::MultipleDynamic` | Passed |
| `D3DConf_12_DynamicDepthBias::PSOReset` | Passed |
| `D3DConf_12_DynamicIBStripCut::SingleDynamic` | Passed |
| `D3DConf_12_DynamicIBStripCut::PSOReset` | Passed |
| `D3DConf_12_DynamicIBStripCut::GenericProgramSingleDynamic` | Passed |
| `D3DConf_12_Raytracing_Barriers#0::BasicBarriers` | Passed |
| `D3DConf_12_Raytracing_Barriers#1::BasicBarriers` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#0` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#1` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#2` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#3` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#4` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#5` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#0` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#1` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#2` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#3` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#4` | Passed |
| `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#5` | Passed |
| `D3DConf_12_Raytracing_CommandListState#0::GlobalRootSignatures` | Passed |
| `D3DConf_12_Raytracing_CommandListState#1::GlobalRootSignatures` | Passed |
| `D3DConf_12_Raytracing_AnyHitTests#0::RunTests` | Passed |
| `D3DConf_12_Raytracing_AnyHitTests#1::RunTests` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#7` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#7` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#7` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#7` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#7` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#0` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#1` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#2` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#3` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#4` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#5` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#6` | Passed |
| `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#7` | Passed |
| `D3DConf_12_Raytracing_HLSLTests#0::SystemValuesAndIntrinsics` | Passed |
| `D3DConf_12_Raytracing_HLSLTests#0::LargeStructs` | Passed |
| `D3DConf_12_Raytracing_HLSLTests#1::SystemValuesAndIntrinsics` | Passed |
| `D3DConf_12_Raytracing_HLSLTests#1::LargeStructs` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#2` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#2` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#2` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#2` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#2` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayAccelerationStructureBindingTest#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayAccelerationStructureBindingTest#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#0#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#0#1` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#1#0` | Passed |
| `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#1#1` | Passed |
| `D3DConf_12_Raytracing_Barycentric#0::BasicBarycentricTest` | Passed |
| `D3DConf_12_Raytracing_Barycentric#1::BasicBarycentricTest` | Passed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#0` | Passed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#1` | Passed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#2` | Passed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#3` | Passed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#4` | Failed |
| `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateAnyhitInvocationsTriangleFan` | Passed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#0` | Passed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#1` | Passed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#2` | Passed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#3` | Passed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#4` | Failed |
| `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateAnyhitInvocationsTriangleFan` | Passed |
| `D3DConf_12_Raytracing_RecursionTests::BasicTests` | Passed |
| `D3DConf_12_Raytracing_IntersectionTests#0::BasicTests` | Passed |
| `D3DConf_12_Raytracing_IntersectionTests#0::FarGeometry` | Passed |
| `D3DConf_12_Raytracing_IntersectionTests#1::BasicTests` | Passed |
| `D3DConf_12_Raytracing_IntersectionTests#1::FarGeometry` | Passed |
| `D3DConf_12_Raytracing_StateObjectTests::EmptyStateObject` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::SimpleStateObject` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#0` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#1` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#2` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#0` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#1` | Passed (device only) |
| `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#2` | Passed (device only) |
| `D3DConf_12_Raytracing_1_1_Followup::AddToStateObject` | Passed |
| `Conf_TrackedWorkload::TestTrackedWorkloadDuration#TrackedWorkload_Render` | Skipped |
| `D3DConf_12_0_VariableShadingRate::PipelineStatistics` | Skipped |
| `D3DConf_12_0_VariableShadingRate::CommandList_Visual` | Skipped |
| `D3DConf_12_0_VariableShadingRate::DiscardCoarsePixels` | Skipped |
| `D3DConf_12_0_VariableShadingRate::CoverageReporting` | Skipped |
| `D3DConf_12_0_VariableShadingRate::CoverageWithConservativeRasterization` | Skipped |
| `D3DConf_12_0_VariableShadingRate::OutputFromVS_Visual` | Skipped |
| `D3DConf_12_0_VariableShadingRate::ScreenspaceImage_Visual` | Skipped |
| `D3DConf_12_0_VariableShadingRate::OutputFromGS_Visual` | Skipped |
| `D3DConf_12_0_VariableShadingRate::PullModel` | Skipped |
| `D3DConf_12_0_VariableShadingRate::CombinerUsage` | Skipped |
| `D3DConf_12_0_VariableShadingRate::SmallScreenspaceImage` | Skipped |
| `D3DConf_12_0_VariableShadingRate::LargeScreenspaceImage` | Skipped |
| `D3DConf_12_0_MeshShaders#0#0::SmallMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::SmallMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::LargeMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::LargeMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumLineMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumLineMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::NoPS` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::ViewInstancing` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::SmallViewInstancingWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumViewInstancingWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithAmplificationWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#0#0::NoPSWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::SmallMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::SmallMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::LargeMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::LargeMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumLineMesh` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumLineMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::NoPS` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::ViewInstancing` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::SmallViewInstancingWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumViewInstancingWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithAmplificationWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#0#1::NoPSWithStats` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::SmallMesh` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::SmallMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::MediumMesh` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithAmplification` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::LargeMesh` | Passed |
| `D3DConf_12_0_MeshShaders#1#0::LargeMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::MediumLineMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::MediumLineMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::NoPS` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::ViewInstancing` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::SmallViewInstancingWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::MediumViewInstancingWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithAmplificationWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#0::NoPSWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::SmallMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::SmallMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::LargeMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::LargeMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumLineMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumLineMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::NoPS` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::ViewInstancing` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::SmallViewInstancingWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumViewInstancingWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithAmplificationWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders#1#1::NoPSWithStats` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::SystemValuesToPS` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::PrimitiveIDTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::PrimitiveIDWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::RayQueryMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::RayQueryMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::GenericProgramRayQueryMesh` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders2::GenericProgramRayQueryMeshWithAmplification` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_MeshShaders3::VariableRateShading` | Not rerun (earlier: Skipped) |
| `D3DConf_12_0_MeshShaders4::MSPrimitivesPipelineStatisticIncludesCulledPrimitives_Capability` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::Clear_MinMip_DecodeToTexture` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::Clear_MinMip_DecodeToBuffer` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::Clear_Array_MinMip` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::Clear_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::Clear_Array_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToTexture_PS` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToBuffer` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::DecodeArray_MinMip` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::DecodeArray_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::DecodeSubrectangles_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_PartialMipChain` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_FullMipChain_TextureEncode` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_FullMipChain_BufferEncode` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback::EncodeDecodeTransitivity_MipRegionUsed` | Not rerun (earlier: Passed) |
| `D3DConf_12_SamplerFeedback2::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToTexture_CS` | Not rerun (earlier: Passed) |
| `D3DConf_12_IndependentDevices::Test` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet0` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet1` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet2` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet3` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet4` | Not rerun (earlier: Passed) |
| `D3DConf_12_LineRasterizationMode::Test#metadataSet5` | Not rerun (earlier: Passed) |
| `D3DConf_12_RenderTargetWriteMask::BasicWriteMaskTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_RenderTargetWriteMask::SamePSOTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_RenderTargetWriteMask::AlphaToCoverageTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_RenderTargetWriteMask::GenericProgramBasicWriteMaskTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_RenderTargetWriteMask::GenericProgramSameSOTest` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_ResourceHeap::MultipleResourcesTest#0` | Not rerun (earlier: Passed) |
| `D3DConf_12_0_ResourceHeap::MultipleResourcesTest#1` | Not rerun (earlier: Passed) |
| `D3DConf_12_Raytracing_RayQuery::Basic` | Not rerun (earlier: Failed (GPU fault)) |
| `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet0` | Not rerun (earlier: Failed (GPU fault)) |
| `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet1` | Not rerun (earlier: Failed (GPU fault)) |
| `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet2` | Not rerun (earlier: Failed) |

## Native D3D12 video

Earlier complete same-source qualification; not rerun after rebuilding the published QEMU tag.

**81 cases.** 45 (55.56%) passed, 3 (3.70%) failed and 33 (40.74%) were skipped.

| Test | Result |
|---|---|
| `Conf_Video11on12::CreateVideoDevice#D3D12Driver` | Passed |
| `Conf_Video11on12::CreateVideoDecoder#D3D12Driver` | Passed |
| `Conf_Video11on12::CheckBufferInfo#D3D12Driver` | Passed |
| `Conf_Video11on12::CreateVideoDecodeOutputView#D3D12Driver` | Passed |
| `Conf_Video11on12::SingleDecodeHEVC#D3D12Driver` | Passed |
| `Conf_Video11on12::SingleDecodeVC1#D3D12Driver` | Skipped |
| `Conf_Video11on12::SingleDecodeH264#D3D12Driver` | Passed |
| `Conf_Video11on12::SingleDecodeVP9#D3D12Driver` | Passed |
| `Conf_Video11on12::GetDecodingStatus#D3D12Driver` | Passed |
| `Conf_Video11on12::CreateVideoProcessor#D3D12Driver` | Skipped |
| `Conf_Video11on12::VideoProcessorSetGet#D3D12Driver` | Skipped |
| `Conf_Video11on12::VideoProcessorBlt#D3D12Driver` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#InterlaceH264#D3D12Driver#SkipVP` | Failed |
| `Conf_Video11on12::DecodeVPBlit#InterlaceH264#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicH264_2#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicH264_2#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicH264_2_1280x720#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicH264_2_1280x720#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicHEVC#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicHEVC#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicVC1#D3D12Driver#SkipVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicVC1#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicVP8#D3D12Driver#SkipVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicVP8#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicVP9#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicVP9#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicH264QR#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicH264QR#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicH264#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicH264#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#PostProcessing#D3D12Driver#SkipVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#PostProcessing#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#BasicHEVC10#D3D12Driver#SkipVP` | Passed |
| `Conf_Video11on12::DecodeVPBlit#BasicHEVC10#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#InterlaceVC1#D3D12Driver#SkipVP` | Skipped |
| `Conf_Video11on12::DecodeVPBlit#InterlaceVC1#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video9on12::CreateVideoDevice#D3D12Driver` | Passed |
| `Conf_Video9on12::CreateVideoDecoder#D3D12Driver` | Passed |
| `Conf_Video9on12::CheckBufferInfo#D3D12Driver` | Passed |
| `Conf_Video9on12::CreateVideoProcessor#D3D12Driver` | Skipped |
| `Conf_Video9on12::VideoProcessorBlt#D3D12Driver` | Skipped |
| `Conf_Video9on12::DecodeVPBlit#BasicVC1#D3D12Driver#SkipVP` | Skipped |
| `Conf_Video9on12::DecodeVPBlit#BasicVC1#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video9on12::DecodeVPBlit#BasicH264#D3D12Driver#SkipVP` | Passed |
| `Conf_Video9on12::DecodeVPBlit#BasicH264#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video9on12::DecodeVPBlit#BasicHEVC#D3D12Driver#SkipVP` | Passed |
| `Conf_Video9on12::DecodeVPBlit#BasicHEVC#D3D12Driver#EnableVP` | Skipped |
| `Conf_Video9on12::DecodeVPBlit#BasicVP9#D3D12Driver#SkipVP` | Passed |
| `Conf_Video9on12::DecodeVPBlit#BasicVP9#D3D12Driver#EnableVP` | Skipped |
| `Conf_VideoNative::CreateVideoDevice#D3D12Driver` | Passed |
| `Conf_VideoNative::CreateVideoDevice_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::CreateVideoDecoder#D3D12Driver` | Passed |
| `Conf_VideoNative::CreateVideoDecoder_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleDecodeH264#D3D12Driver#RefSwitchOn` | Passed |
| `Conf_VideoNative::SingleDecodeH264#D3D12Driver#RefSwitchOff` | Passed |
| `Conf_VideoNative::SingleDecodeH264_VM#D3D12Driver#RefSwitchOn` | Passed |
| `Conf_VideoNative::SingleDecodeH264_VM#D3D12Driver#RefSwitchOff` | Passed |
| `Conf_VideoNative::MultiDecodeSingleCommandListH264#D3D12Driver` | Passed |
| `Conf_VideoNative::MultiDecodeSingleCommandListH264_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::MultiResSingleCommandListH264#D3D12Driver` | Passed |
| `Conf_VideoNative::MultiResSingleCommandListH264_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::DecodePredicationH264#D3D12Driver` | Passed |
| `Conf_VideoNative::DecodePredicationH264_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoDecode#metadataSet0#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoDecode#metadataSet1#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoDecode_VM#metadataSet0#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoDecode_VM#metadataSet1#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoProcess#metadataSet0#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoProcess#metadataSet1#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoProcess_VM#metadataSet0#D3D12Driver` | Passed |
| `Conf_VideoNative::SingleCommandListTimestampsVideoProcess_VM#metadataSet1#D3D12Driver` | Passed |
| `Conf_VideoNative::VideoProcessAndDecodeMarkers#D3D12Driver` | Failed |
| `Conf_VideoNative::VideoProcessAndDecodeMarkers_VM#D3D12Driver` | Failed |
| `Conf_VideoNative::VideoProcessFramesPredication#D3D12Driver` | Passed |
| `Conf_VideoNative::VideoProcessFramesPredication_VM#D3D12Driver` | Passed |
| `Conf_VideoNative::CreateVideoEncoder#D3D12Driver` | Skipped |
| `Conf_VideoNative::CreateVideoEncoder_VM#D3D12Driver` | Skipped |
| `Conf_VideoDecodeHistogram::SingleFrameDecodeH264` | Skipped |
| `Conf_VideoDecodeHistogram::SingleFrameDecodeVP9` | Skipped |
| `Conf_VideoDecodeHistogram::SingleFrameDecodeHEVC` | Skipped |
| `Conf_VideoDecodeHistogram::SingleFrameDecodeHEVC10` | Skipped |

## H.264 and HEVC encoder properties

Earlier complete same-source qualification; not rerun after rebuilding the published QEMU tag.

**39 cases.** 38 (97.44%) passed, 1 (2.56%) failed and 0 (0.00%) were skipped.

| Test | Result |
|---|---|
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1610` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1611` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1600` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1601` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1206` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1207` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1208` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1209` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1210` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1211` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1405` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1406` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1407` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1408` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1409` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1410` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1411` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1412` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1413` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1612` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1200` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1201` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1202` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1203` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1204` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1205` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1400` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1401` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1402` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1403` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1404` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1602` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1603` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1604` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1605` | Failed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1606` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1607` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1608` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1609` | Passed |

## Earlier encoder quality results

These 10 separate cases were last tested on earlier encoder builds and were not rerun on December 10, 2026.

| Test | Result |
|---|---|
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1505` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1506` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1507` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1508` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1513` | Skipped |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1500` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1501` | Passed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1502` | Failed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1503` | Failed |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1504` | Skipped |
