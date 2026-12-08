# HLK D3D12 core — complete cleanup-branch qualification results

- Date: 2026-12-07. Apple M5 Max host; Windows 11 ARM64 VM freshly created for qualification (16 GiB RAM, 8 GiB dedicated GPU memory, 2 CPU cores, 400 GB disk). Windows payload deployed through the normal VM-start agent path.
- Tested AppSandbox source tree fingerprint (SHA256 of Git tree entries excluding reports): 73ad7652c045925d02901909d54988f350ba46d637164d68f39761e8ad797571
- QEMU revision: 901ca4493749bf08d7c6698394b41d8bf3219814
- Mesa revision: a0826191678c62200915f421bc752305467b7c63
- UMD SHA256: 124DBFF22CC9921AD989E33E4D31B13F8F137E4BB252FE43AAE6384094393BC5
- Host Metal core SHA256: aba840db9b7b09c9b70600303fcd4b80994f6d5d95f11d5a86e5fc7bb58b91d0
- QEMU staged SHA256: d6713fedff4d1a673f8d1fabc593b90c31d2b238e6254b4ad1a1326406833ce5
- Development package SHA256: e3e02f88157f3fbc7a12d2969ae9aadb670ae94f27dbb0d5d2be6f5ff8e949af
- Microsoft D3D12 core test DLL SHA256: 82FA3448BFFE2A8598C08C212DC0518D231D80F084466A00CA33C67BF5BCF0E5
- Microsoft TAEF runner SHA256: 7EC2CF72276BF069A484BFBF9AE3B1894D334A58C3DD776A81EA879FCBEFB215
- Full selected suite (1396 core and 2 BAR1 cases): 1141/1398 verified positive cases; 1126 verified GPU execution passes, 15 device-only passes, 85 GPU test failures, 5 native GPU faults, 167 skipped.
- After the full run, `DxilConfTest::AtomicsShared64Test` passed in isolation with exact UMD and native queue identity. Its full-run native fault remains recorded in the raw receipt.
- Unique verified pass cases after recheck: 1142/1398. All 1,141 previously verified positive cases retained. The additional positive case is `D3DConf_12_UnrestrictedVertexAlignment::UnalignedVertexBuffer`.
- All 92 previously regressed graphics resource-binding cases passed in this full run. Four pre-existing native faults remain. This is the selected D3D12 core suite, not all HLK certification tests, and does not establish equivalent conformance on every Apple GPU family.

## Final reconciled results

| Classification | Cases |
|---|---:|
| Verified GPU execution passes | 1127 |
| Verified device-only passes | 15 |
| GPU test failures | 85 |
| Native GPU faults | 4 |
| Skipped cases | 167 |
| **Total** | **1398** |

## Verified GPU execution passes (1127)

1. `D3DConf_12_0_RTVPFromVSDS::RenderToArray`
2. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421000000000000010000000`
3. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000010000000000000`
4. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000010000010000010`
5. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421000000000000010000000`
6. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000010000000000000`
7. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000010000010000010`
8. `D3DConf_12_0_CountersAndQueries::MultiUAVCounterResourceTest`
9. `D3DConf_12_0_CountersAndQueries::DynamicIndexUAVWithCounterTest`
10. `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet0`
11. `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet1`
12. `D3DConf_12_0_Multiengine::ComputeThenCopy#metadataSet2`
13. `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet0`
14. `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet1`
15. `D3DConf_12_0_Multiengine::RenderThenCopy#metadataSet2`
16. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet0`
17. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet1`
18. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet2`
19. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet3`
20. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet4`
21. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet5`
22. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet6`
23. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet7`
24. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet8`
25. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet9`
26. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet10`
27. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet11`
28. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet12`
29. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet13`
30. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet14`
31. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet15`
32. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet16`
33. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet17`
34. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet18`
35. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet19`
36. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet20`
37. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet21`
38. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet22`
39. `D3DConf_12_0_Multiengine::TwoPhasesThenCopy#metadataSet23`
40. `D3DConf_12_0_Multiengine::SimultaneousAccessResource`
41. `D3DConf_12_0_oStencilRef#metadataSet0::ConformanceTest`
42. `D3DConf_12_0_ROV#metadataSet0#0::ConformanceTest`
43. `D3DConf_12_0_ROV#metadataSet0#1::ConformanceTest`
44. `D3DConf_12_0_ROV#metadataSet0#2::ConformanceTest`
45. `D3DConf_12_0_ROV#metadataSet0#3::ConformanceTest`
46. `D3DConf_12_0_ROV#metadataSet0#4::ConformanceTest`
47. `D3DConf_12_0_ROV#metadataSet0#5::ConformanceTest`
48. `D3DConf_12_0_ROV#metadataSet0#6::ConformanceTest`
49. `D3DConf_12_0_ROV#metadataSet0#7::ConformanceTest`
50. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#0`
51. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#1`
52. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#2`
53. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#3`
54. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#4`
55. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#5`
56. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#6`
57. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#7`
58. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#8`
59. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#9`
60. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#10`
61. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#11`
62. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#12`
63. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#13`
64. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#14`
65. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#15`
66. `D3DConf_12_0_TypedUAVLoad#metadataSet0::IHVBringUpTest#16`
67. `D3DConf_12_0_TypedUAVLoad#metadataSet0::AllOrNothingSubsetConformance`
68. `D3DConf_12_0_TypedUAVLoad#metadataSet0::Revised999E5UAVTest`
69. `D3DConf_12_0_Binding::StressBind`
70. `D3DConf_12_0_Bundle::CommandListDestructionTest`
71. `D3DConf_12_0_Bundle::CommandListDestructionTestVM`
72. `D3DConf_12_0_Bundle::BundlePsoTest#0#0`
73. `D3DConf_12_0_Bundle::BundlePsoTest#0#1`
74. `D3DConf_12_0_Bundle::BundlePsoTest#0#2`
75. `D3DConf_12_0_Bundle::BundlePsoTest#0#3`
76. `D3DConf_12_0_Bundle::BundlePsoTest#1#0`
77. `D3DConf_12_0_Bundle::BundlePsoTest#1#1`
78. `D3DConf_12_0_Bundle::BundlePsoTest#1#2`
79. `D3DConf_12_0_Bundle::BundlePsoTest#1#3`
80. `D3DConf_12_0_Bundle::BundlePsoTest#2#0`
81. `D3DConf_12_0_Bundle::BundlePsoTest#2#1`
82. `D3DConf_12_0_Bundle::BundlePsoTest#2#2`
83. `D3DConf_12_0_Bundle::BundlePsoTest#2#3`
84. `D3DConf_12_0_Bundle::BundleDispatchTest`
85. `D3DConf_12_0_Bundle::BundleRootSignatureSwitchTest`
86. `D3DConf_12_0_Bundle::BundleInputLayoutTest#0`
87. `D3DConf_12_0_Bundle::BundleInputLayoutTest#1`
88. `D3DConf_12_0_Bundle::BundleInputLayoutTest#2`
89. `D3DConf_12_0_Bundle::BundleInputLayoutTest#3`
90. `D3DConf_12_0_Bundle::BundleInputLayoutTest#4`
91. `D3DConf_12_0_Bundle::BundleInputLayoutTest#5`
92. `D3DConf_12_0_Bundle::BundleInputLayoutTest#6`
93. `D3DConf_12_0_Bundle::BundleInputLayoutTest#7`
94. `D3DConf_12_0_Bundle::BundleInputLayoutTest#8`
95. `D3DConf_12_0_Bundle::BundleInputLayoutTest#9`
96. `D3DConf_12_0_Bundle::BundleInputLayoutTest#10`
97. `D3DConf_12_0_Bundle::BundleInputLayoutTest#11`
98. `D3DConf_12_0_Bundle::BundleInputLayoutTest#12`
99. `D3DConf_12_0_Bundle::BundleInputLayoutTest#13`
100. `D3DConf_12_0_Bundle::BundleInputLayoutTest#14`
101. `D3DConf_12_0_Bundle::BundleInputLayoutTest#15`
102. `D3DConf_12_0_Bundle::BundleInputLayoutTest#16`
103. `D3DConf_12_0_Bundle::BundleInputLayoutTest#17`
104. `D3DConf_12_0_Bundle::BundleInputLayoutTest#18`
105. `D3DConf_12_0_Bundle::BundleInputLayoutTest#19`
106. `D3DConf_12_0_Bundle::BundleInputLayoutTest#20`
107. `D3DConf_12_0_Bundle::BundleInputLayoutTest#21`
108. `D3DConf_12_0_Bundle::BundleInputLayoutTest#22`
109. `D3DConf_12_0_Bundle::BundleInputLayoutTest#23`
110. `D3DConf_12_0_Bundle::BundleInputLayoutTest#24`
111. `D3DConf_12_0_Bundle::BundleInputLayoutTest#25`
112. `D3DConf_12_0_Bundle::BundleInputLayoutTest#26`
113. `D3DConf_12_0_Bundle::BundleInputLayoutTest#27`
114. `D3DConf_12_0_Bundle::BundleInputLayoutTest#28`
115. `D3DConf_12_0_Bundle::BundleInputLayoutTest#29`
116. `D3DConf_12_0_Bundle::BundleInputLayoutTest#30`
117. `D3DConf_12_0_Bundle::BundleInputLayoutTest#31`
118. `D3DConf_12_0_Bundle::BundleInputLayoutTest#32`
119. `D3DConf_12_0_Bundle::BundleInputLayoutTest#33`
120. `D3DConf_12_0_Bundle::BundleInputLayoutTest#34`
121. `D3DConf_12_0_Bundle::BundleInputLayoutTest#35`
122. `D3DConf_12_0_Bundle::BundleInputLayoutTest#36`
123. `D3DConf_12_0_Bundle::BundleInputLayoutTest#37`
124. `D3DConf_12_0_Bundle::BundleInputLayoutTest#38`
125. `D3DConf_12_0_Bundle::BundleInputLayoutTest#39`
126. `D3DConf_12_0_Bundle::BundleDescriptorTableTest`
127. `D3DConf_12_0_Bundle::BundleRootConstantInheritanceTest`
128. `D3DConf_12_0_Bundle::BundleImmediateConstantBufferTest`
129. `D3DConf_12_0_Bundle::BundleResubmitTest`
130. `D3DConf_12_0_Bundle::BundleResetTest`
131. `D3DConf_12_0_Bundle::DCLResubmitTest`
132. `D3DConf_12_0_Bundle::BundleBlendFactorTest`
133. `D3DConf_12_0_Bundle::BundleStencilReferenceTest`
134. `D3DConf_12_0_DirectCommandList::SetViewportsTest`
135. `D3DConf_12_0_DirectCommandList::SetViewportsTestVM`
136. `D3DConf_12_0_DirectCommandList::SetBlendFactorTest#0`
137. `D3DConf_12_0_DirectCommandList::SetBlendFactorTest#1`
138. `D3DConf_12_0_DirectCommandList::SetStencilReferenceTest`
139. `D3DConf_12_0_DirectCommandList::SetScissorsTest`
140. `D3DConf_12_0_DirectCommandList::LongCommandListsExecutionTest#0`
141. `D3DConf_12_0_DirectCommandList::CommandAllocatorResetTest#0`
142. `D3DConf_12_0_DirectCommandList::CommandAllocatorResetTestVM#0`
143. `D3DConf_12_0_DirectCommandList::DirectCommandListResetTest`
144. `D3DConf_12_0_DirectCommandList::NullPSOGraphicsTest`
145. `D3DConf_12_0_DirectCommandList::NullPSOComputeTest`
146. `D3DConf_12_0_DirectCommandList::ExtendedCommandInfo`
147. `D3DConf_12_0_EnhancedBarriers::BasicBufferBarriers`
148. `D3DConf_12_0_EnhancedBarriers::BasicTextureBarriers`
149. `D3DConf_12_0_EnhancedBarriers::BasicGlobalBarriers`
150. `D3DConf_12_0_EnhancedBarriers::AliasingWithDataSharing`
151. `D3DConf_12_0_EnhancedBarriers::AliasingWithDiscard`
152. `D3DConf_12_0_EnhancedBarriers::SelfCopy`
153. `D3DConf_12_0_EnhancedBarriers::ConcurrentReadWriteTexture`
154. `D3DConf_12_0_EnhancedBarriers::ConcurrentReadWriteBuffer`
155. `D3DConf_12_0_EnhancedBarriers::QueueSpecificLayouts`
156. `D3DConf_12_0_EnhancedBarriers::CommonTextureUAVAccessNoBarrier`
157. `D3DConf_12_0_EnhancedBarriers::BarrierSubresources`
158. `D3DConf_12_0_EnhancedBarriers::UndefinedLayoutBefore`
159. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Upload Buffers`
160. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Upload Buffers`
161. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Upload Buffers`
162. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Default Buffers`
163. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Default Buffers`
164. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Default Buffers`
165. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Default Buffers (Shared)`
166. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Default Buffers (Shared)`
167. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Default Buffers (Shared)`
168. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Committed Custom (Readback) Buffers`
169. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Placed Custom (Readback) Buffers`
170. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#4 Commands with Reserved Custom (Readback) Buffers`
171. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#ArgumentBufferOffset > 0`
172. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#CommandCount > MaxCommandCount`
173. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#0 Commands`
174. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#CPU-specified CommandCount`
175. `D3DConf_12_0_IndirectDraw::IndirectDrawTest#Predicated Rendering`
176. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Upload Buffers`
177. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Upload Buffers`
178. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Upload Buffers`
179. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Default Buffers`
180. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Default Buffers`
181. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Default Buffers`
182. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Default Buffers (Shared)`
183. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Default Buffers (Shared)`
184. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Default Buffers (Shared)`
185. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Committed Custom (Readback) Buffers`
186. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Placed Custom (Readback) Buffers`
187. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#4 Commands with Reserved Custom (Readback) Buffers`
188. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#ArgumentBufferOffset > 0`
189. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#CommandCount > MaxCommandCount`
190. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#0 Commands`
191. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#CPU-specified CommandCount`
192. `D3DConf_12_0_IndirectDraw::IndirectDrawTestVM#Predicated Rendering`
193. `D3DConf_12_0_IndirectDraw::IndirectDrawBundleTest#1 Draw from a Bundle`
194. `D3DConf_12_0_IndirectDraw::IndirectDrawBundleTest#1 DrawIndexed from a Bundle`
195. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Basic Dispatch`
196. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Dispatch Bundle`
197. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Predicated Dispatch`
198. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#3`
199. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#4`
200. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#5`
201. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#6`
202. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#7`
203. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Basic Dispatch on Compute Queue`
204. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#9`
205. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#10`
206. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#11`
207. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#12`
208. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#13`
209. `D3DConf_12_0_IndirectDraw::IndirectDispatchTest#Dispatch on Compute Queue with Committed Default Buffers`
210. `D3DConf_12_0_IndirectDraw::IndirectDrawStressTest`
211. `D3DConf_12_0_IndirectDraw::ExtendedCommandInfo`
212. `D3DConf_12_0_IndirectDraw::IncrementingConstant`
213. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingTest#0`
214. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingTest#1`
215. `D3DConf_12_0_MultiThreaded#metadataSet0::GenericProgramMultiThreadedRecordingTest#0`
216. `D3DConf_12_0_MultiThreaded#metadataSet0::GenericProgramMultiThreadedRecordingTest#1`
217. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#0`
218. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#1`
219. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#2`
220. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingSpeedTest#3`
221. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#0`
222. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#1`
223. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedRecordingConstantBufferTest#2`
224. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#0`
225. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#1`
226. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedExecutionTest#2`
227. `D3DConf_12_0_MultiThreaded#metadataSet0::MultiThreadedCreateRecordExecuteTest`
228. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet0`
229. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet1`
230. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet2`
231. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet3`
232. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet4`
233. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test#metadataSet5`
234. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test1D`
235. `D3DConf_12_0_MismatchedRenderTargetDimensions::Test3D`
236. `D3DConf_12_0_ReservedResource::UpdateMappingTest`
237. `D3DConf_12_0_ReservedResource::CopyMappingTest`
238. `D3DConf_12_0_ReservedResource::CopyTilesTest#0`
239. `D3DConf_12_0_ReservedResource::CopyTilesTest#1`
240. `D3DConf_12_0_ResourceBarrier::ResourceBarrierBufferPermutationTest`
241. `D3DConf_12_0_ResourceBarrier::ResourceBarrierPermutationTest`
242. `D3DConf_12_0_ResourceBarrier::ResourceBarrierBatchTest`
243. `D3DConf_12_0_ResourceBarrier::ResourceBarrierDepthPermutationTest`
244. `D3DConf_12_0_ResourceBarrier::ResourceSerialization#metadataSet0`
245. `D3DConf_12_0_ResourceBarrier::ResourceSerialization#metadataSet1`
246. `D3DConf_12_0_ResourceBarrierDepthStencil::DepthReadStencilWrite`
247. `D3DConf_12_0_ResourceBarrierDepthStencil::DepthWriteStencilRead`
248. `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTest#0`
249. `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTest#1`
250. `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTestVM#0`
251. `D3DConf_12_0_ResourceBinding::BasicAPIIndexVertexTestVM#1`
252. `D3DConf_12_0_ResourceBinding::BasicAPIDepthStencilTest`
253. `D3DConf_12_0_ResourceBinding::BasicAPIStreamOutTest`
254. `D3DConf_12_0_ResourceBinding::GenericProgramBasicAPIStreamOutTest`
255. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000000011`
256. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000010001`
257. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0411000000000000010000020000`
258. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000000000`
259. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000000011`
260. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000010000`
261. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000010011`
262. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000020001`
263. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0412000000000000010000020010`
264. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000000010`
265. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000010001`
266. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000010010`
267. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000000000010000020000`
268. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000000001`
269. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000010001`
270. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000000001`
271. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000010011`
272. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000020000`
273. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000000000010000020011`
274. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000000010`
275. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010000`
276. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010001`
277. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000010011`
278. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000000011`
279. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000010001`
280. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0411000000000000010000020000`
281. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000000000`
282. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000000011`
283. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000010000`
284. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000010011`
285. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000020001`
286. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0412000000000000010000020010`
287. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000000010`
288. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000010001`
289. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000010010`
290. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000000000010000020000`
291. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000000001`
292. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000010001`
293. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000000001`
294. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000010011`
295. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000020000`
296. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000000000010000020011`
297. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000000010`
298. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010000`
299. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010001`
300. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000010011`
301. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000000011`
302. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000010001`
303. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0411000000000000010000020000`
304. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000000000`
305. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000000011`
306. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000010000`
307. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000010011`
308. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000020001`
309. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0412000000000000010000020010`
310. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000000010`
311. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000010001`
312. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000010010`
313. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000000000010000020000`
314. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000000001`
315. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000010001`
316. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000000001`
317. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000010011`
318. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000020000`
319. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000000000010000020011`
320. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000000010`
321. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010000`
322. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010001`
323. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000010011`
324. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000000011`
325. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000010001`
326. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0411000000000000010000020000`
327. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000000000`
328. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000000011`
329. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000010000`
330. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000010011`
331. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000020001`
332. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0412000000000000010000020010`
333. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000000010`
334. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000010001`
335. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000010010`
336. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000000000010000020000`
337. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000000001`
338. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000010001`
339. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000000001`
340. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000010011`
341. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000020000`
342. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000000000010000020011`
343. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000000010`
344. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010000`
345. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010001`
346. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000010011`
347. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000000011`
348. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000010001`
349. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0411000000000000010000020000`
350. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000000000`
351. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000000011`
352. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000010000`
353. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000010011`
354. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000020001`
355. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0412000000000000010000020010`
356. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000000010`
357. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000010001`
358. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000010010`
359. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000000000010000020000`
360. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000000001`
361. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000010001`
362. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000000001`
363. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000010011`
364. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000020000`
365. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000000000010000020011`
366. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000000010`
367. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010000`
368. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010001`
369. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000010011`
370. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000000011`
371. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000010001`
372. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0411000000000000010000020000`
373. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000000000`
374. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000000011`
375. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000010000`
376. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000010011`
377. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000020001`
378. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0412000000000000010000020010`
379. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000000010`
380. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000010001`
381. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000010010`
382. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000000000010000020000`
383. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000000001`
384. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000010001`
385. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000000001`
386. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000010011`
387. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000020000`
388. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000000000010000020011`
389. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000000010`
390. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010000`
391. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010001`
392. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000010011`
393. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000000011`
394. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000010001`
395. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0411000000000000010000020000`
396. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000000000`
397. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000000011`
398. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000010000`
399. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000010011`
400. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000020001`
401. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0412000000000000010000020010`
402. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000000010`
403. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000010001`
404. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000010010`
405. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000000000010000020000`
406. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000000001`
407. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000010001`
408. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000000001`
409. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000010011`
410. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000020000`
411. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000000000010000020011`
412. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000000010`
413. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010000`
414. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010001`
415. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000010011`
416. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000000011`
417. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000010001`
418. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0411000000000000010000020000`
419. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000000000`
420. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000000011`
421. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000010000`
422. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000010011`
423. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000020001`
424. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0412000000000000010000020010`
425. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000000010`
426. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000010001`
427. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000010010`
428. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000000000010000020000`
429. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000000001`
430. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000010001`
431. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000000001`
432. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000010011`
433. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000020000`
434. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000000000010000020011`
435. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000000010`
436. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010000`
437. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010001`
438. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000010011`
439. `D3DConf_12_0_ResourceBinding::OutOfOrderOverlappingTest#0`
440. `D3DConf_12_0_ResourceBinding::CopyDescriptorSimpleNSVtoSVTest#0`
441. `D3DConf_12_0_ResourceBinding::CopyDescriptorTest#0`
442. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#0`
443. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#1`
444. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#2`
445. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#0#3`
446. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#0`
447. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#1`
448. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#2`
449. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#1#3`
450. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#0`
451. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#1`
452. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#2`
453. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#2#3`
454. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#0`
455. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#1`
456. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#2`
457. `D3DConf_12_0_ResourceBinding::CopyDescriptorScatterGatherTest#0#3#3`
458. `D3DConf_12_0_ResourceBinding::ShaderResourceVisibilityTest`
459. `D3DConf_12_0_ResourceBinding::NullDescriptorTest#0`
460. `D3DConf_12_0_ResourceBinding::NullDescriptorTestCompute#0`
461. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#0`
462. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#1`
463. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#2`
464. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingTest#0#3`
465. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#0`
466. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#1`
467. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#2`
468. `D3DConf_12_0_ResourceBinding::DeferredDescriptorEditingComputeTest#0#3`
469. `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM50Test#0`
470. `D3DConf_12_0_ResourceBinding::MaxSamplerDescriptorHeapSizeSM50Test#0`
471. `D3DConf_12_0_ResourceBinding::MaxSamplerDescriptorHeapSizeSM51Test#0`
472. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#0`
473. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#1`
474. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#2`
475. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#0#3`
476. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#0`
477. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#1`
478. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#2`
479. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#1#3`
480. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#0`
481. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#1`
482. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#2`
483. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#2#3`
484. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#0`
485. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#1`
486. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#2`
487. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#3#3`
488. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#0`
489. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#1`
490. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#2`
491. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#4#3`
492. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#0`
493. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#1`
494. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#2`
495. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#5#3`
496. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#0`
497. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#1`
498. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#2`
499. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#6#3`
500. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#0`
501. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#1`
502. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#2`
503. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#7#3`
504. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#0`
505. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#1`
506. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#2`
507. `D3DConf_12_0_ResourceBinding::RootSignatureVariationTest#8#3`
508. `D3DConf_12_0_ResourceBinding::DegenerateRootSignatureTest`
509. `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM51Test#0`
510. `D3DConf_12_0_ResourceBinding::MaxDescriptorHeapSizeSM51Test#1`
511. `D3DConf_12_0_ResourceBinding::MaxBindTestTier1#metadataSet0#0`
512. `D3DConf_12_0_ResourceBinding::MaxBindTestTier1#metadataSet0#1`
513. `D3DConf_12_0_ResourceBinding::MaxBindTestTier2#metadataSet0#0`
514. `D3DConf_12_0_ResourceBinding::ClearGraphicsRootArguments`
515. `D3DConf_12_0_ResourceBinding::ClearComputeRootArguments`
516. `D3DConf_12_0_ResourceClear::ClearColorTest#0`
517. `D3DConf_12_0_ResourceClear::ClearColorTest#1`
518. `D3DConf_12_0_ResourceClear::ClearColorTest#2`
519. `D3DConf_12_0_ResourceClear::ClearColorTest#3`
520. `D3DConf_12_0_ResourceClear::ClearColorTest#4`
521. `D3DConf_12_0_ResourceClear::ClearColorTest#5`
522. `D3DConf_12_0_ResourceClear::ClearColorTest#6`
523. `D3DConf_12_0_ResourceClear::ClearColorTest#7`
524. `D3DConf_12_0_ResourceClear::ClearColorTest#8`
525. `D3DConf_12_0_ResourceClear::ClearColorTest#9`
526. `D3DConf_12_0_ResourceClear::ClearColorTest#10`
527. `D3DConf_12_0_ResourceClear::ClearColorTest#11`
528. `D3DConf_12_0_ResourceClear::ClearColorTest#12`
529. `D3DConf_12_0_ResourceClear::ClearColorTest#13`
530. `D3DConf_12_0_ResourceClear::ClearColorTest#14`
531. `D3DConf_12_0_ResourceClear::ClearColorTest#15`
532. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#0#0`
533. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#0#1`
534. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#1#0`
535. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#0#1#1`
536. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#0#0`
537. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#0#1`
538. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#1#0`
539. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#0#1#1#1`
540. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#0#0`
541. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#0#1`
542. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#1#0`
543. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#0#1#1`
544. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#0#0`
545. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#0#1`
546. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#1#0`
547. `D3DConf_12_0_ResourceClear::ClearDepthStencilTest#1#1#1#1`
548. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#0#0`
549. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#0#1`
550. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#1#0`
551. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#0#1#1`
552. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#0#0`
553. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#0#1`
554. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#1#0`
555. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#0#1#1#1`
556. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#0#0`
557. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#0#1`
558. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#1#0`
559. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#0#1#1`
560. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#0#0`
561. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#0#1`
562. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#1#0`
563. `D3DConf_12_0_ResourceClear::ClearDepthStencilTestVM#1#1#1#1`
564. `D3DConf_12_0_ResourceCopy::DepthCopyTest`
565. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#0`
566. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#1`
567. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#2`
568. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#3`
569. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTest#4`
570. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTestMultiQueue#0`
571. `D3DConf_12_0_ResourceCopy::LargeResourceCopyTestMultiQueueWithCompute#0`
572. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#0`
573. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#1`
574. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#2`
575. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#3`
576. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#4`
577. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#5`
578. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#6`
579. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#7`
580. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT#8`
581. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#0`
582. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#1`
583. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#2`
584. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#3`
585. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#4`
586. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#5`
587. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#6`
588. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#7`
589. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferMisc#0`
590. `D3DConf_12_0_ResourceHeap::PlacedViewsTest#0`
591. `D3DConf_12_0_ResourceHeap::PlacedViewsTest#1`
592. `D3DConf_12_0_ResourceHeap::PlacedViewsTest#2`
593. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4210000000000000000000001`
594. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4210000000000000000000101`
595. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4310000000100000100000000`
596. `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#0`
597. `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#1`
598. `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#2`
599. `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#4`
600. `D3DConf_12_0_ResourceHeap::MultiHeapsResidencyTest`
601. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#0`
602. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#1`
603. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#0#2`
604. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#0`
605. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#1`
606. `D3DConf_12_0_ResourceHeap::HeapOfUnalignedSizeTest#1#2`
607. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421000000010000000000000`
608. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000000000010`
609. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000010000000`
610. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000020000001000001000000`
611. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000020001001001000000000`
612. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000022001000001000000000`
613. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000001300000000000022001001001002000000`
614. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000000001300000000000020001001000001000000`
615. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010000300000000000020000000000000000000`
616. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010000300000000000022000000001001000000`
617. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000020000001000001000000`
618. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000020001001001000000000`
619. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000022001000001000000000`
620. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000001300000000000022001001001002000000`
621. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000000001300000000000020001001000001000000`
622. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010000300000000000020000000000000000000`
623. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010000300000000000022000000001001000000`
624. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersLimitStress`
625. `D3DConf_12_0_ResourceBindingAdditional::IndexBufferFormatAndStripCut`
626. `D3DConf_12_0_ResourceBindingAdditional::NullIBVBSOV`
627. `D3DConf_12_0_ResourceBindingAdditional::SRVSwizzle`
628. `D3DConf_12_0_ResourceBindingAdditional::RelaxedCasting`
629. `D3DConf_12_0_Residency::MiscResidencyTest`
630. `D3DConf_12_RelaxedFormatCasting::FormatListCasting`
631. `D3DConf_12_CrossDimensionCopy::Copy3Dto2D`
632. `D3DConf_12_CrossDimensionCopy::Copy3Dto1D`
633. `D3DConf_12_CrossDimensionCopy::Copy2Dto1D`
634. `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutRowPitchAlignment`
635. `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutOffsetAlignment`
636. `D3DConf_12_UnrestrictedAlignmentOffsetCopy::CopyWithoutRowPitchAndOffsetAlignment`
637. `D3DConf_12_SampleNonNormalized::SampleNonNormalizedDynamic`
638. `D3DConf_12_SampleNonNormalized::SampleNonNormalizedStatic`
639. `D3DConf_12_0_TimingData::AsyncTiming`
640. `D3DConf_12_0_GPUSynchronization#metadataSet0::SignalFenceFromCommandQueueTest`
641. `D3DConf_12_0_GPUSynchronization#metadataSet0::SignalFenceDirectlyTest`
642. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#0`
643. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#1`
644. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForSingleFenceTest#2`
645. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#0`
646. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#1`
647. `D3DConf_12_0_GPUSynchronization#metadataSet0::MultiThreadsWaitForMultiFencesTest#2`
648. `D3DConf_12_1_PSOdedupe::ConformanceTest`
649. `DxilConfTest::OutOfBoundsTest`
650. `DxilConfTest::SaturateTest`
651. `DxilConfTest::SignTest`
652. `DxilConfTest::Int64Test`
653. `DxilConfTest::LifetimeIntrinsicTest`
654. `DxilConfTest::WaveIntrinsicsInPSTest`
655. `DxilConfTest::PartialDerivTest`
656. `DxilConfTest::BasicShaderModel61`
657. `DxilConfTest::BasicShaderModel63`
658. `DxilConfTest::BarycentricsTest`
659. `DxilConfTest::ComputeRawBufferLdStI32`
660. `DxilConfTest::ComputeRawBufferLdStFloat`
661. `DxilConfTest::ComputeRawBufferLdStI64`
662. `DxilConfTest::ComputeRawBufferLdStDouble`
663. `DxilConfTest::ComputeRawBufferLdStI16`
664. `DxilConfTest::ComputeRawBufferLdStHalf`
665. `DxilConfTest::GraphicsRawBufferLdStI32`
666. `DxilConfTest::GraphicsRawBufferLdStFloat`
667. `DxilConfTest::GraphicsRawBufferLdStI64`
668. `DxilConfTest::GraphicsRawBufferLdStDouble`
669. `DxilConfTest::GraphicsRawBufferLdStI16`
670. `DxilConfTest::GraphicsRawBufferLdStHalf`
671. `DxilConfTest::QuadReadTest`
672. `DxilConfTest::AtomicsTest`
673. `DxilConfTest::PackUnpackTest#PackUnpack`
674. `DxilConfTest::DerivativesTest`
675. `DxilConfTest::ComputeSampleTest`
676. `DxilConfTest::SignatureResourcesTest`
677. `DxilConfTest::DynamicResourcesTest`
678. `DxilConfTest::WaveSizeTest`
679. `DxilConfTest::WaveSizeRangeTest`
680. `DxilConfTest::Atomics64Test`
681. `DxilConfTest::AtomicsTyped64Test`
682. `DxilConfTest::AtomicsShared64Test`
683. `DxilConfTest::AtomicsFloatTest`
684. `DxilConfTest::AtomicsRawHeap64Test`
685. `DxilConfTest::HelperLaneTest`
686. `DxilConfTest::HelperLaneTestWave`
687. `DxilConfTest::DynamicResourcesDynamicIndexingTest`
688. `DxilConfTest::QuadAnyAll`
689. `DxilConfTest::ATOProgOffset`
690. `DxilConfTest::ATOSampleCmpLevelTest`
691. `DxilConfTest::ATOWriteMSAATest`
692. `DxilConfTest::ATORawGather`
693. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveSum`
694. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAllEqual`
695. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAnyTrue`
696. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveMax`
697. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveMin`
698. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveAllTrue`
699. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveCountBits`
700. `DxilConfTest::WaveIntrinsicsActiveIntTest#WaveActiveProduct`
701. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUMax`
702. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitOr`
703. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitAnd`
704. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUMin`
705. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUSum`
706. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveBitXor`
707. `DxilConfTest::WaveIntrinsicsActiveUintTest#WaveActiveUProduct`
708. `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixProduct`
709. `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixSum`
710. `DxilConfTest::WaveIntrinsicsPrefixIntTest#WavePrefixCountBits`
711. `DxilConfTest::WaveIntrinsicsPrefixUintTest#WavePrefixUSum`
712. `DxilConfTest::WaveIntrinsicsPrefixUintTest#WavePrefixUProduct`
713. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitXor`
714. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixCountBits`
715. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixSum`
716. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitAnd`
717. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixBitOr`
718. `DxilConfTest::WaveIntrinsicsSM65IntTest#WaveMultiPrefixProduct`
719. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitAnd`
720. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitOr`
721. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUSum`
722. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUProduct`
723. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUBitXor`
724. `DxilConfTest::WaveIntrinsicsSM65UintTest#WaveMultiPrefixUCountBits`
725. `DxilConfTest::UnaryFloatOpTest#Htan`
726. `DxilConfTest::UnaryFloatOpTest#Atan`
727. `DxilConfTest::UnaryFloatOpTest#Tan`
728. `DxilConfTest::UnaryFloatOpTest#Round_ni`
729. `DxilConfTest::UnaryFloatOpTest#Round_ne`
730. `DxilConfTest::UnaryFloatOpTest#Round_z`
731. `DxilConfTest::UnaryFloatOpTest#IsInf`
732. `DxilConfTest::UnaryFloatOpTest#Exp`
733. `DxilConfTest::UnaryFloatOpTest#Frc`
734. `DxilConfTest::UnaryFloatOpTest#Asin`
735. `DxilConfTest::UnaryFloatOpTest#Log`
736. `DxilConfTest::UnaryFloatOpTest#Sqrt`
737. `DxilConfTest::UnaryFloatOpTest#Hcos`
738. `DxilConfTest::UnaryFloatOpTest#Acos`
739. `DxilConfTest::UnaryFloatOpTest#Round_pi`
740. `DxilConfTest::UnaryFloatOpTest#IsFinite`
741. `DxilConfTest::UnaryFloatOpTest#IsNaN`
742. `DxilConfTest::UnaryFloatOpTest#Hsin`
743. `DxilConfTest::UnaryFloatOpTest#Sin`
744. `DxilConfTest::UnaryFloatOpTest#Rsqrt`
745. `DxilConfTest::UnaryFloatOpTest#Cos`
746. `DxilConfTest::UnaryFloatOpTest#FAbs`
747. `DxilConfTest::BinaryFloatOpTest#FMul`
748. `DxilConfTest::BinaryFloatOpTest#FAdd`
749. `DxilConfTest::BinaryFloatOpTest#FDiv`
750. `DxilConfTest::BinaryFloatOpTest#FMin`
751. `DxilConfTest::BinaryFloatOpTest#FSub`
752. `DxilConfTest::TertiaryFloatOpTest#FMad`
753. `DxilConfTest::UnaryHalfOpTest#Round_neHalf`
754. `DxilConfTest::UnaryHalfOpTest#TanHalf`
755. `DxilConfTest::UnaryHalfOpTest#Round_piHalf`
756. `DxilConfTest::UnaryHalfOpTest#AtanHalf`
757. `DxilConfTest::UnaryHalfOpTest#AcosHalf`
758. `DxilConfTest::UnaryHalfOpTest#Round_niHalf`
759. `DxilConfTest::UnaryHalfOpTest#SinHalf`
760. `DxilConfTest::UnaryHalfOpTest#HsinHalf`
761. `DxilConfTest::UnaryHalfOpTest#HcosHalf`
762. `DxilConfTest::UnaryHalfOpTest#Round_zHalf`
763. `DxilConfTest::UnaryHalfOpTest#FrcHalf`
764. `DxilConfTest::UnaryHalfOpTest#FAbsHalf`
765. `DxilConfTest::UnaryHalfOpTest#AsinHalf`
766. `DxilConfTest::UnaryHalfOpTest#CosHalf`
767. `DxilConfTest::UnaryHalfOpTest#HtanHalf`
768. `DxilConfTest::UnaryHalfOpTest#RsqrtHalf`
769. `DxilConfTest::UnaryHalfOpTest#SqrtHalf`
770. `DxilConfTest::BinaryHalfOpTest#FDivHalf`
771. `DxilConfTest::BinaryHalfOpTest#FMinHalf`
772. `DxilConfTest::BinaryHalfOpTest#FMulHalf`
773. `DxilConfTest::BinaryHalfOpTest#FAddHalf`
774. `DxilConfTest::BinaryHalfOpTest#FSubHalf`
775. `DxilConfTest::TertiaryHalfOpTest#FMadHalf`
776. `DxilConfTest::CBufferTestHalf`
777. `DxilConfTest::UnaryIntOpTest#FirstbitLo`
778. `DxilConfTest::UnaryIntOpTest#FirstbitSHi`
779. `DxilConfTest::UnaryIntOpTest#Countbits`
780. `DxilConfTest::UnaryIntOpTest#Bfrev`
781. `DxilConfTest::BinaryIntOpTest#IMul`
782. `DxilConfTest::BinaryIntOpTest#Shl`
783. `DxilConfTest::BinaryIntOpTest#Or`
784. `DxilConfTest::BinaryIntOpTest#LShr`
785. `DxilConfTest::BinaryIntOpTest#ISub`
786. `DxilConfTest::BinaryIntOpTest#IDiv`
787. `DxilConfTest::BinaryIntOpTest#IAdd`
788. `DxilConfTest::BinaryIntOpTest#And`
789. `DxilConfTest::BinaryIntOpTest#IMin`
790. `DxilConfTest::BinaryIntOpTest#IMax`
791. `DxilConfTest::BinaryIntOpTest#Xor`
792. `DxilConfTest::TertiaryIntOpTest#IMad`
793. `DxilConfTest::UnaryUintOpTest#FirstbitHi`
794. `DxilConfTest::BinaryUintOpTest#USub`
795. `DxilConfTest::BinaryUintOpTest#UMul`
796. `DxilConfTest::BinaryUintOpTest#UAddc`
797. `DxilConfTest::BinaryUintOpTest#UMin`
798. `DxilConfTest::BinaryUintOpTest#UMax`
799. `DxilConfTest::BinaryUintOpTest#UAdd`
800. `DxilConfTest::BinaryUintOpTest#UDiv`
801. `DxilConfTest::TertiaryUintOpTest#UMad`
802. `DxilConfTest::UnaryInt16OpTest#BfrevBit16`
803. `DxilConfTest::UnaryInt16OpTest#FirstbitSHiBit16`
804. `DxilConfTest::UnaryInt16OpTest#FirstbitLoBit16`
805. `DxilConfTest::BinaryInt16OpTest#XorBit16`
806. `DxilConfTest::BinaryInt16OpTest#AndBit16`
807. `DxilConfTest::BinaryInt16OpTest#UMulBit16`
808. `DxilConfTest::BinaryInt16OpTest#IMaxBit16`
809. `DxilConfTest::BinaryInt16OpTest#USubBit16`
810. `DxilConfTest::BinaryInt16OpTest#IMinBit16`
811. `DxilConfTest::BinaryInt16OpTest#UAddBit16`
812. `DxilConfTest::BinaryInt16OpTest#ShlBit16`
813. `DxilConfTest::BinaryInt16OpTest#LShrBit16`
814. `DxilConfTest::BinaryInt16OpTest#ISubBit16`
815. `DxilConfTest::BinaryInt16OpTest#IAddBit16`
816. `DxilConfTest::BinaryInt16OpTest#IMulBit16`
817. `DxilConfTest::BinaryInt16OpTest#OrBit16`
818. `DxilConfTest::TertiaryInt16OpTest#IMadBit16`
819. `DxilConfTest::UnaryUint16OpTest#FirstbitHiBit16`
820. `DxilConfTest::BinaryUint16OpTest#UMaxBit16`
821. `DxilConfTest::BinaryUint16OpTest#UMinBit16`
822. `DxilConfTest::TertiaryUint16OpTest#UMadBit16`
823. `DxilConfTest::DotTest#Dot`
824. `DxilConfTest::Dot2AddHalfTest#Dot2AddHalf`
825. `DxilConfTest::Dot4AddI8PackedTest#Dot4AddI8Packed`
826. `DxilConfTest::Dot4AddU8PackedTest#Dot4AddU8Packed`
827. `DxilConfTest::Msad4Test#Bfi`
828. `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormFTZ`
829. `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormAny`
830. `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormAny`
831. `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormAny`
832. `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormFTZ`
833. `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormFTZ`
834. `DxilConfTest::DenormBinaryFloatOpTest#FDivDenormPreserve`
835. `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormFTZ`
836. `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormPreserve`
837. `DxilConfTest::DenormBinaryFloatOpTest#FSubDenormAny`
838. `DxilConfTest::DenormBinaryFloatOpTest#FAddDenormPreserve`
839. `DxilConfTest::DenormBinaryFloatOpTest#FMulDenormPreserve`
840. `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormPreserve`
841. `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormAny`
842. `DxilConfTest::DenormTertiaryFloatOpTest#FMadDenormFTZ`
843. `D3DConf_12_0_ShaderDisassembly::SimpleGraphicsPSO`
844. `D3DConf_12_0_ShaderDisassembly::FullPipelineGraphicsPSO`
845. `D3DConf_12_0_ShaderDisassembly::ComputePSO`
846. `D3DConf_12_0_ShaderCache::D3D11AndD3D12MatchSupport`
847. `D3DConf_12_0_DepthBoundsTest::TestDBTLimitedWrites`
848. `D3DConf_12_0_DepthBoundsTest::TestDBTBundle`
849. `D3DConf_12_0_DepthBoundsTest::TestDBTNoDB`
850. `D3DConf_12_0_DepthBoundsTest::TestDBTNoDBRange01`
851. `D3DConf_12_0_DepthBoundsTest::TestDBTRangeMinMax`
852. `D3DConf_12_0_DepthBoundsTest::TestDBTInvertedRange`
853. `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet0`
854. `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet1`
855. `D3DConf_12_0_ProgrammableMSAA::TestStandardSamplePositions_UAV#metadataSet2`
856. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1`
857. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet0`
858. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet1`
859. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier1_UAV#metadataSet2`
860. `D3DConf_12_0_ProgrammableMSAA::TestResourceCopy`
861. `D3DConf_12_0_ProgrammableMSAA::TestDecompress`
862. `D3DConf_12_0_CopyQueueTimestamps::SingleCommandListTimestamps#metadataSet0`
863. `D3DConf_12_0_CopyQueueTimestamps::SingleCommandListTimestamps#metadataSet1`
864. `D3DConf_12_0_CopyQueueTimestamps::CrossCommandListTimestamps`
865. `D3DConf_12_LatestUMDVersions::ConsistentWDDM2_4Support`
866. `D3DConf_12_LatestUMDVersions::ConsistentWDDM2_7Support`
867. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet0`
868. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet1`
869. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet2`
870. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet3`
871. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet4`
872. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet5`
873. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet6`
874. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet7`
875. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet8`
876. `D3DConf_12_0_ViewInstancing::ViewInstancing#metadataSet9`
877. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet0`
878. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet1`
879. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet2`
880. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet3`
881. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet4`
882. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet5`
883. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet6`
884. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet7`
885. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet8`
886. `D3DConf_12_0_ViewInstancing::GenericProgramViewInstancing#metadataSet9`
887. `D3DConf_12_5_RenderPass::BeginningAccessDiscard_NoTDR`
888. `D3DConf_12_5_RenderPass::BeginningAccessClear`
889. `D3DConf_12_5_RenderPass::EndingAccessResolve`
890. `D3DConf_12_5_RenderPass::IntraRenderPassSetDescriptorHeaps`
891. `D3DConf_12_5_RenderPass::IntraCommandListSuspendResume`
892. `D3DConf_12_5_RenderPass::InterCommandListSuspendResume`
893. `D3DConf_12_5_RenderPass::ResolveSubresourceRegionCompatibility`
894. `D3DConf_12_5_RenderPass::PreserveLocalSRV`
895. `D3DConf_12_5_RenderPass::PreserveLocalUAV`
896. `D3DConf_12_5_RenderPass::PreserveLocalRender`
897. `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalRender`
898. `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalSRV`
899. `D3DConf_12_5_RenderPass::InterCommandListPreserveLocalUAV`
900. `D3DConf_12_5_RenderPass::AdditionalWidthHeight`
901. `D3DConf_12_5_RenderPass::DSVReadOnly`
902. `D3DConf_12_5_RenderPass::MSAALocalPreserveSRV`
903. `D3DConf_12_5_RenderPass::InterCommandListAdditionalWidthHeight`
904. `D3DConf_12_5_RenderPass::InterCommandListDSVReadOnly`
905. `D3DConf_12_5_RenderPass::InterCommandListMSAALocalPreserveSRV`
906. `D3DConf_12_5_RenderPass::SurfaceFlowTest`
907. `D3DConf_12_5_RenderPass::InterCommandListSurfaceFlowTest`
908. `D3DConf_12_InvertedViewports::InvertedHeight`
909. `D3DConf_12_InvertedViewports::InvertedDepth`
910. `D3DConf_12_InvertedViewports::InvertedDepth2`
911. `D3DConf_12_Blend::AlphaBlendFactor`
912. `D3DConf_12_UnrestrictedVertexAlignment::UnalignedVertexBuffer`
913. `D3DConf_12_Stencil::FrontAndBackStencil`
914. `D3DConf_12_DDI0097::TriangleFan`
915. `D3DConf_12_DynamicDepthBias::SingleDynamic`
916. `D3DConf_12_DynamicDepthBias::MultipleDynamic`
917. `D3DConf_12_DynamicDepthBias::PSOReset`
918. `D3DConf_12_DynamicIBStripCut::SingleDynamic`
919. `D3DConf_12_DynamicIBStripCut::PSOReset`
920. `D3DConf_12_DynamicIBStripCut::GenericProgramSingleDynamic`
921. `D3DConf_12_Raytracing_Barriers#0::BasicBarriers`
922. `D3DConf_12_Raytracing_Barriers#1::BasicBarriers`
923. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#0`
924. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#1`
925. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#2`
926. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#3`
927. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#4`
928. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet0#5`
929. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#0`
930. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#1`
931. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#2`
932. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#3`
933. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#4`
934. `D3DConf_12_Raytracing::AccelerationStructureBuild#metadataSet1#5`
935. `D3DConf_12_Raytracing_CommandListState#0::GlobalRootSignatures`
936. `D3DConf_12_Raytracing_CommandListState#1::GlobalRootSignatures`
937. `D3DConf_12_Raytracing_AnyHitTests#0::RunTests`
938. `D3DConf_12_Raytracing_AnyHitTests#1::RunTests`
939. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#0`
940. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#1`
941. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#2`
942. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#3`
943. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#4`
944. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#5`
945. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#6`
946. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#0#7`
947. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#0`
948. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#1`
949. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#2`
950. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#3`
951. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#4`
952. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#5`
953. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#6`
954. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#1#7`
955. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#0`
956. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#1`
957. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#2`
958. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#3`
959. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#4`
960. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#5`
961. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#6`
962. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#2#7`
963. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#0`
964. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#1`
965. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#2`
966. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#3`
967. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#4`
968. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#5`
969. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#6`
970. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#3#7`
971. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#0`
972. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#1`
973. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#2`
974. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#3`
975. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#4`
976. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#5`
977. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#6`
978. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#4#7`
979. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#0`
980. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#1`
981. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#2`
982. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#3`
983. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#4`
984. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#5`
985. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#6`
986. `D3DConf_12_Raytracing_ShaderTables::InvokeRaytracingShadersTest#5#7`
987. `D3DConf_12_Raytracing_HLSLTests#0::SystemValuesAndIntrinsics`
988. `D3DConf_12_Raytracing_HLSLTests#0::LargeStructs`
989. `D3DConf_12_Raytracing_HLSLTests#1::SystemValuesAndIntrinsics`
990. `D3DConf_12_Raytracing_HLSLTests#1::LargeStructs`
991. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#0`
992. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#1`
993. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#0#2`
994. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#0`
995. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#1`
996. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#1#2`
997. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#0`
998. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#1`
999. `D3DConf_12_Raytracing_TraceRay::TestTraceRayFaceCulling#2#2`
1000. `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#0`
1001. `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#1`
1002. `D3DConf_12_Raytracing_TraceRay::TestTraceRayOpaqueFlags#2`
1003. `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#0`
1004. `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#1`
1005. `D3DConf_12_Raytracing_TraceRay::TestTraceRayInstanceMasks#2`
1006. `D3DConf_12_Raytracing_TraceRay::TestTraceRayAccelerationStructureBindingTest#0`
1007. `D3DConf_12_Raytracing_TraceRay::TestTraceRayAccelerationStructureBindingTest#1`
1008. `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#0#0`
1009. `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#0#1`
1010. `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#1#0`
1011. `D3DConf_12_Raytracing_TraceRay::TestTraceRayEmptyAccelerationStructure#1#1`
1012. `D3DConf_12_Raytracing_Barycentric#0::BasicBarycentricTest`
1013. `D3DConf_12_Raytracing_Barycentric#1::BasicBarycentricTest`
1014. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#0`
1015. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#1`
1016. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#2`
1017. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#3`
1018. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateAnyhitInvocationsTriangleFan`
1019. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#0`
1020. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#1`
1021. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#2`
1022. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#3`
1023. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateAnyhitInvocationsTriangleFan`
1024. `D3DConf_12_Raytracing_RecursionTests::BasicTests`
1025. `D3DConf_12_Raytracing_IntersectionTests#0::BasicTests`
1026. `D3DConf_12_Raytracing_IntersectionTests#0::FarGeometry`
1027. `D3DConf_12_Raytracing_IntersectionTests#1::BasicTests`
1028. `D3DConf_12_Raytracing_IntersectionTests#1::FarGeometry`
1029. `D3DConf_12_Raytracing_1_1_Followup::AddToStateObject`
1030. `D3DConf_12_0_MeshShaders#0#0::SmallMesh`
1031. `D3DConf_12_0_MeshShaders#0#0::SmallMeshWithAmplification`
1032. `D3DConf_12_0_MeshShaders#0#0::MediumMesh`
1033. `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithAmplification`
1034. `D3DConf_12_0_MeshShaders#0#0::LargeMesh`
1035. `D3DConf_12_0_MeshShaders#0#0::LargeMeshWithAmplification`
1036. `D3DConf_12_0_MeshShaders#0#0::MediumLineMesh`
1037. `D3DConf_12_0_MeshShaders#0#0::MediumLineMeshWithAmplification`
1038. `D3DConf_12_0_MeshShaders#0#0::NoPS`
1039. `D3DConf_12_0_MeshShaders#0#0::ViewInstancing`
1040. `D3DConf_12_0_MeshShaders#0#0::SmallViewInstancingWithAmplification`
1041. `D3DConf_12_0_MeshShaders#0#0::MediumViewInstancingWithAmplification`
1042. `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithStats`
1043. `D3DConf_12_0_MeshShaders#0#0::MediumMeshWithAmplificationWithStats`
1044. `D3DConf_12_0_MeshShaders#0#0::NoPSWithStats`
1045. `D3DConf_12_0_MeshShaders#0#1::SmallMesh`
1046. `D3DConf_12_0_MeshShaders#0#1::SmallMeshWithAmplification`
1047. `D3DConf_12_0_MeshShaders#0#1::MediumMesh`
1048. `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithAmplification`
1049. `D3DConf_12_0_MeshShaders#0#1::LargeMesh`
1050. `D3DConf_12_0_MeshShaders#0#1::LargeMeshWithAmplification`
1051. `D3DConf_12_0_MeshShaders#0#1::MediumLineMesh`
1052. `D3DConf_12_0_MeshShaders#0#1::MediumLineMeshWithAmplification`
1053. `D3DConf_12_0_MeshShaders#0#1::NoPS`
1054. `D3DConf_12_0_MeshShaders#0#1::ViewInstancing`
1055. `D3DConf_12_0_MeshShaders#0#1::SmallViewInstancingWithAmplification`
1056. `D3DConf_12_0_MeshShaders#0#1::MediumViewInstancingWithAmplification`
1057. `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithStats`
1058. `D3DConf_12_0_MeshShaders#0#1::MediumMeshWithAmplificationWithStats`
1059. `D3DConf_12_0_MeshShaders#0#1::NoPSWithStats`
1060. `D3DConf_12_0_MeshShaders#1#0::SmallMesh`
1061. `D3DConf_12_0_MeshShaders#1#0::SmallMeshWithAmplification`
1062. `D3DConf_12_0_MeshShaders#1#0::MediumMesh`
1063. `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithAmplification`
1064. `D3DConf_12_0_MeshShaders#1#0::LargeMesh`
1065. `D3DConf_12_0_MeshShaders#1#0::LargeMeshWithAmplification`
1066. `D3DConf_12_0_MeshShaders#1#0::MediumLineMesh`
1067. `D3DConf_12_0_MeshShaders#1#0::MediumLineMeshWithAmplification`
1068. `D3DConf_12_0_MeshShaders#1#0::NoPS`
1069. `D3DConf_12_0_MeshShaders#1#0::ViewInstancing`
1070. `D3DConf_12_0_MeshShaders#1#0::SmallViewInstancingWithAmplification`
1071. `D3DConf_12_0_MeshShaders#1#0::MediumViewInstancingWithAmplification`
1072. `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithStats`
1073. `D3DConf_12_0_MeshShaders#1#0::MediumMeshWithAmplificationWithStats`
1074. `D3DConf_12_0_MeshShaders#1#0::NoPSWithStats`
1075. `D3DConf_12_0_MeshShaders#1#1::SmallMesh`
1076. `D3DConf_12_0_MeshShaders#1#1::SmallMeshWithAmplification`
1077. `D3DConf_12_0_MeshShaders#1#1::MediumMesh`
1078. `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithAmplification`
1079. `D3DConf_12_0_MeshShaders#1#1::LargeMesh`
1080. `D3DConf_12_0_MeshShaders#1#1::LargeMeshWithAmplification`
1081. `D3DConf_12_0_MeshShaders#1#1::MediumLineMesh`
1082. `D3DConf_12_0_MeshShaders#1#1::MediumLineMeshWithAmplification`
1083. `D3DConf_12_0_MeshShaders#1#1::NoPS`
1084. `D3DConf_12_0_MeshShaders#1#1::ViewInstancing`
1085. `D3DConf_12_0_MeshShaders#1#1::SmallViewInstancingWithAmplification`
1086. `D3DConf_12_0_MeshShaders#1#1::MediumViewInstancingWithAmplification`
1087. `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithStats`
1088. `D3DConf_12_0_MeshShaders#1#1::MediumMeshWithAmplificationWithStats`
1089. `D3DConf_12_0_MeshShaders#1#1::NoPSWithStats`
1090. `D3DConf_12_0_MeshShaders2::SystemValuesToPS`
1091. `D3DConf_12_0_MeshShaders2::PrimitiveIDTest`
1092. `D3DConf_12_0_MeshShaders2::PrimitiveIDWithAmplification`
1093. `D3DConf_12_0_MeshShaders2::RayQueryMesh`
1094. `D3DConf_12_0_MeshShaders2::RayQueryMeshWithAmplification`
1095. `D3DConf_12_0_MeshShaders2::GenericProgramRayQueryMesh`
1096. `D3DConf_12_0_MeshShaders2::GenericProgramRayQueryMeshWithAmplification`
1097. `D3DConf_12_0_MeshShaders4::MSPrimitivesPipelineStatisticIncludesCulledPrimitives_Capability`
1098. `D3DConf_12_SamplerFeedback::Clear_MinMip_DecodeToTexture`
1099. `D3DConf_12_SamplerFeedback::Clear_MinMip_DecodeToBuffer`
1100. `D3DConf_12_SamplerFeedback::Clear_Array_MinMip`
1101. `D3DConf_12_SamplerFeedback::Clear_MipRegionUsed`
1102. `D3DConf_12_SamplerFeedback::Clear_Array_MipRegionUsed`
1103. `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToTexture_PS`
1104. `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToBuffer`
1105. `D3DConf_12_SamplerFeedback::CreateMap_WriteFeedbackAndTranscode_MipRegionUsed`
1106. `D3DConf_12_SamplerFeedback::DecodeArray_MinMip`
1107. `D3DConf_12_SamplerFeedback::DecodeArray_MipRegionUsed`
1108. `D3DConf_12_SamplerFeedback::DecodeSubrectangles_MipRegionUsed`
1109. `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_PartialMipChain`
1110. `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_FullMipChain_TextureEncode`
1111. `D3DConf_12_SamplerFeedback::EncodeAndDecode_MinMip_FullMipChain_BufferEncode`
1112. `D3DConf_12_SamplerFeedback::EncodeDecodeTransitivity_MipRegionUsed`
1113. `D3DConf_12_SamplerFeedback2::CreateMap_WriteFeedbackAndTranscode_MinMip_DecodeToTexture_CS`
1114. `D3DConf_12_IndependentDevices::Test`
1115. `D3DConf_12_LineRasterizationMode::Test#metadataSet0`
1116. `D3DConf_12_LineRasterizationMode::Test#metadataSet1`
1117. `D3DConf_12_LineRasterizationMode::Test#metadataSet2`
1118. `D3DConf_12_LineRasterizationMode::Test#metadataSet3`
1119. `D3DConf_12_LineRasterizationMode::Test#metadataSet4`
1120. `D3DConf_12_LineRasterizationMode::Test#metadataSet5`
1121. `D3DConf_12_RenderTargetWriteMask::BasicWriteMaskTest`
1122. `D3DConf_12_RenderTargetWriteMask::SamePSOTest`
1123. `D3DConf_12_RenderTargetWriteMask::AlphaToCoverageTest`
1124. `D3DConf_12_RenderTargetWriteMask::GenericProgramBasicWriteMaskTest`
1125. `D3DConf_12_RenderTargetWriteMask::GenericProgramSameSOTest`
1126. `D3DConf_12_0_ResourceHeap::MultipleResourcesTest#0`
1127. `D3DConf_12_0_ResourceHeap::MultipleResourcesTest#1`

## Verified device-only passes (15)

1. `DxilConfTest::BasicComputeTest`
2. `DxilConfTest::BasicTriangleTest`
3. `DxilConfTest::BasicTriangleOpTest`
4. `DxilConfTest::BasicTriangleOpTestHalf`
5. `DxilConfTest::WaveIntrinsicsTest`
6. `DxilConfTest::WaveIntrinsicsDDITest`
7. `D3DConf_12_LatestUMDVersions::ConformanceTest`
8. `D3DConf_12_Raytracing_StateObjectTests::EmptyStateObject`
9. `D3DConf_12_Raytracing_StateObjectTests::SimpleStateObject`
10. `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#0`
11. `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#1`
12. `D3DConf_12_Raytracing_StateObjectTests::ComplexStateObject#2`
13. `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#0`
14. `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#1`
15. `D3DConf_12_Raytracing_StateObjectTests::AddToStateObject#2`

## GPU test failures (85)

1. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000000100012`
2. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000010100011`
3. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421100100000000010100013`
4. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100000000000100013`
5. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100010000000100011`
6. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431100100010000010100012`
7. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000000100012`
8. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000010100011`
9. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421100100000000010100013`
10. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100000000000100013`
11. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100010000000100011`
12. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431100100010000010100012`
13. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000020010`
14. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0421000000010000010000020011`
15. `D3DConf_12_0_ResourceBinding::RootConstantTest#0#0431000000010000010000020001`
16. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000020010`
17. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0421000000010000010000020011`
18. `D3DConf_12_0_ResourceBinding::RootConstantComputeTest#0#0431000000010000010000020001`
19. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000020010`
20. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0421000000010000010000020011`
21. `D3DConf_12_0_ResourceBinding::RootCBVTest#0#0431000000010000010000020001`
22. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000020010`
23. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0421000000010000010000020011`
24. `D3DConf_12_0_ResourceBinding::RootComputeCBVTest#0#0431000000010000010000020001`
25. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000020010`
26. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0421000000010000010000020011`
27. `D3DConf_12_0_ResourceBinding::RootSRVTest#0#0431000000010000010000020001`
28. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000020010`
29. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0421000000010000010000020011`
30. `D3DConf_12_0_ResourceBinding::RootComputeSRVTest#0#0431000000010000010000020001`
31. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000020010`
32. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0421000000010000010000020011`
33. `D3DConf_12_0_ResourceBinding::RootUAVTest#0#0431000000010000010000020001`
34. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000020010`
35. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0421000000010000010000020011`
36. `D3DConf_12_0_ResourceBinding::RootComputeUAVTest#0#0431000000010000010000020001`
37. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000110`
38. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000120`
39. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000000000001000130`
40. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4211001000100000101000111`
41. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000001000120`
42. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000101000130`
43. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000000000101000131`
44. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000100000001000110`
45. `D3DConf_12_0_ResourceHeap::HeapCPUAccessTest#4311001000100000101000121`
46. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421000000010000010000020`
47. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421100100010000000100012`
48. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0421100100010000010100011`
49. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431000000010000000000020`
50. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431100100010000000100011`
51. `D3DConf_12_0_ResourceHeap::CPU_MMU_Isolation#0431100100010000010100012`
52. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000000300000000000023000010001001200000`
53. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000000300000000000023000011001001100000`
54. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000001300000000000021000010001001300000`
55. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000010000300000000000022000000001002000000`
56. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431000000010001300000000000022001001001002000000`
57. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100000001300000000000021000011001001300000`
58. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100000001300000000000023000011001001200000`
59. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#431100100010001300000000000023000010001001100000`
60. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000000300000000000023000010001001200000`
61. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000000300000000000023000011001001100000`
62. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000001300000000000021000010001001300000`
63. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000010000300000000000022000000001002000000`
64. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431000000010001300000000000022001001001002000000`
65. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100000001300000000000021000011001001300000`
66. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100000001300000000000023000011001001200000`
67. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#431100100010001300000000000023000010001001100000`
68. `D3DConf_12_0_ResourceBindingAdditional_Internal::SystemReservedRootSignatureSpace`
69. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#0`
70. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#1`
71. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#2`
72. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#3`
73. `D3DConf_12_0_TimingData::RedBlue`
74. `D3DConf_12_0_TimingData::SimpleETWCheck`
75. `D3DConf_12_0_TimingData::HistoryBufferFormat`
76. `D3DConf_12_0_TimingData::BundleMarkersEnabled`
77. `D3DConf_12_0_TimingData::BundleMarkersDisabled`
78. `D3DConf_12_0_TimingData::TimestampRange`
79. `D3DConf_12_0_TimingData::BundleRundownDisabled`
80. `D3DConf_12_0_TimingData::CopyTimestamps`
81. `D3DConf_12_0_TimingData::ComputeTimestamps`
82. `D3DConf_12_1_AllocationInfo::ConformanceTest`
83. `D3DConf_12_Raytracing_Watertightness#0::TestNoDuplicateHitTessellatedPlane#4`
84. `D3DConf_12_Raytracing_Watertightness#1::TestNoDuplicateHitTessellatedPlane#4`
85. `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet2`

## Native GPU faults (4)

1. `D3DConf_12_0_ResourceBinding::MaxBindTestTier3#metadataSet0#0`
2. `D3DConf_12_Raytracing_RayQuery::Basic`
3. `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet0`
4. `D3DConf_12_Raytracing_RayQuery::SkipFlags#metadataSet1`

## Skipped cases (167)

1. `D3DConf_12_0_ConsRas#metadataSet0::IHVBringUpTest`
2. `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTier1`
3. `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTier2`
4. `D3DConf_12_0_ConsRas#metadataSet0::OuterCoverageTopLeftRule`
5. `D3DConf_12_0_ConsRas#metadataSet0::InnerCoverageConformance`
6. `D3DConf_12_0_ConsRas#metadataSet0::PostSnapDegenerateTest`
7. `D3DConf_12_0_ConsRas#metadataSet0::PostSnapDegenerateCullBackfaceTest`
8. `D3DConf_12_0_ConsRas#metadataSet0::PixelBoundaryPostSnapDegenerateTest`
9. `D3DConf_12_0_ConsRas#metadataSet0::SVCoverageTIRTest`
10. `D3DConf_12_0_ConsRas#metadataSet0::SVCoverageMSAATest`
11. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0421000000010000000000020`
12. `D3DConf_12_0_CountersAndQueries::QueryHeapSizeTest#0431000000000000010000020`
13. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0421000000010000000000020`
14. `D3DConf_12_0_CountersAndQueries::QueryHeapRangeTest#0431000000000000010000020`
15. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet0`
16. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet1`
17. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet2`
18. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet3`
19. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet4`
20. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet5`
21. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet6`
22. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet7`
23. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet8`
24. `D3DConf_12_0_Multiengine::SimultaneousAccess#metadataSet9`
25. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet0`
26. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet1`
27. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet2`
28. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet3`
29. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet4`
30. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet5`
31. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet6`
32. `D3DConf_12_Displayable::DisplayableTexturesCreationTest#metadataSet7`
33. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet0`
34. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet1`
35. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet2`
36. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet3`
37. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet4`
38. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet5`
39. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet6`
40. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet7`
41. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet8`
42. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet9`
43. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet10`
44. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet11`
45. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet12`
46. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet13`
47. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet14`
48. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet15`
49. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet16`
50. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet17`
51. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet18`
52. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet19`
53. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet20`
54. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet21`
55. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet22`
56. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet23`
57. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet24`
58. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet25`
59. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet26`
60. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet27`
61. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet28`
62. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet29`
63. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet30`
64. `D3DConf_12_Displayable::ShareDisplayableTextures12to11#metadataSet31`
65. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet0`
66. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet1`
67. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet2`
68. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet3`
69. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet4`
70. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet5`
71. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet6`
72. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet7`
73. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet8`
74. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet9`
75. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet10`
76. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet11`
77. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet12`
78. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet13`
79. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet14`
80. `D3DConf_12_Displayable::ShareDisplayableTextures12to12#metadataSet15`
81. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet0`
82. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet1`
83. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet2`
84. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet3`
85. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet4`
86. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet5`
87. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet6`
88. `D3DConf_12_Displayable::ShareDisplayableTextures11to12#metadataSet7`
89. `D3DConf_12_GPUUploadHeaps::BufferUploadAndReadback`
90. `D3DConf_12_GPUUploadHeaps::TextureUploadAndReadback`
91. `D3DConf_12_GPUUploadHeaps::BasicGPUUploadHeapUse`
92. `D3DConf_12_HeapTests::SrvToUavCopyTest`
93. `D3DConf_12_HeapTests::SrvToUavCopyTestWithCustomHeaps`
94. `D3DConf_12_HeapTests::CustomHeapsPlacementTest`
95. `D3DConf_12_HeapTests::CustomBufferResourceVATest`
96. `D3DConf_12_0_ReservedResource::Tier4Test`
97. `D3DConf_12_0_ReservedResource::Tier4ShaderAccessTest`
98. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#0`
99. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#1`
100. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#2`
101. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#3`
102. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#4`
103. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#5`
104. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#6`
105. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#7`
106. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferUINT64#8`
107. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#8`
108. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#9`
109. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferBarrier#10`
110. `D3DConf_12_0_ResourceCopy::AtomicCopyBufferMisc#1`
111. `D3DConf_12_0_ResourceHeap::OverlappingResourcesTest#3`
112. `D3DConf_12_0_ResourceMap::StandardSwizzleTest`
113. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#411100100000001300000000000021001010001001000000`
114. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#412000000000000300000000000023000000001001000000`
115. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421000000010000300000000000023000000001000000000`
116. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100000000300000000000023001011001001300000`
117. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100010000300000000000021001010001001100000`
118. `D3DConf_12_0_ResourceBindingAdditional::StaticSamplersBasic#421100100010001300000000000021001011001001200000`
119. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#411100100000001300000000000021001010001001000000`
120. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#412000000000000300000000000023000000001001000000`
121. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421000000010000300000000000023000000001000000000`
122. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100000000300000000000023001011001001300000`
123. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100010000300000000000021001010001001100000`
124. `D3DConf_12_0_ResourceBindingAdditional::GenericProgramStaticSamplersBasic#421100100010001300000000000021001011001001200000`
125. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#4`
126. `D3DConf_12_0_WriteBufferImmediate::BasicWriteBufferImmediateTest#5`
127. `DxilConfTest::IsNormalTest`
128. `DxilConfTest::IsSpecialFloatHalfOpTest#IsInfHalf`
129. `DxilConfTest::IsSpecialFloatHalfOpTest#IsFiniteHalf`
130. `DxilConfTest::IsSpecialFloatHalfOpTest#IsNaNHalf`
131. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet0`
132. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet1`
133. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet2`
134. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet3`
135. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet4`
136. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet5`
137. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet6`
138. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet7`
139. `D3DConf_12_0_GlobalRealtimeCommandQueuePriority::GlobalRealtimePriority#metadataSet8`
140. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2`
141. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2_UAV#metadataSet0`
142. `D3DConf_12_0_ProgrammableMSAA::TestSamplePositionsTier2_UAV#metadataSet1`
143. `D3DConf_12_MCDM::ConsistentSupport`
144. `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#AYUV_YCBCR_FULL_G22_LEFT_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709`
145. `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_AYUV_YCBCR_FULL_G22_LEFT_P709`
146. `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709`
147. `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#EDGE_CASES_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709_to_AYUV_YCBCR_FULL_G22_LEFT_P709`
148. `VideoBlit::TestVideoBlitBetweenColorSpacesAndFormats#EDGE_CASES_AYUV_YCBCR_FULL_G22_LEFT_P709_to_R8G8B8A8_UNORM_RGB_FULL_G22_NONE_P709`
149. `D3DConf_12_4_ContentProtection::Share12to11`
150. `D3DConf_12_4_ContentProtection::Share12to12`
151. `D3DConf_12_4_ContentProtection::Share11To12`
152. `D3DConf_12_4_ContentProtection::ShareDisplayable12To11`
153. `D3DConf_12_4_ContentProtection::VPBlitDisplayable11And12Interop`
154. `Conf_TrackedWorkload::TestTrackedWorkloadDuration#TrackedWorkload_Render`
155. `D3DConf_12_0_VariableShadingRate::PipelineStatistics`
156. `D3DConf_12_0_VariableShadingRate::CommandList_Visual`
157. `D3DConf_12_0_VariableShadingRate::DiscardCoarsePixels`
158. `D3DConf_12_0_VariableShadingRate::CoverageReporting`
159. `D3DConf_12_0_VariableShadingRate::CoverageWithConservativeRasterization`
160. `D3DConf_12_0_VariableShadingRate::OutputFromVS_Visual`
161. `D3DConf_12_0_VariableShadingRate::ScreenspaceImage_Visual`
162. `D3DConf_12_0_VariableShadingRate::OutputFromGS_Visual`
163. `D3DConf_12_0_VariableShadingRate::PullModel`
164. `D3DConf_12_0_VariableShadingRate::CombinerUsage`
165. `D3DConf_12_0_VariableShadingRate::SmallScreenspaceImage`
166. `D3DConf_12_0_VariableShadingRate::LargeScreenspaceImage`
167. `D3DConf_12_0_MeshShaders3::VariableRateShading`

## Video-property and native video qualification — 2026-12-08

- Apple M5 Max; Windows 11 ARM64, 10 CPU cores, 16 GiB system RAM, 8 GiB dedicated GPU memory. Actual hardware adapter and Media Foundation transforms; normal VM-start GPU deployment.
- Source tree fingerprint excluding reports: 98e652f36e6ebadc02beb3f9ce305d65c21c0ed2620a4aa7a8922f2e3b9c23f0
- QEMU revision: 95bb2501a7c688d8d81d1f3899f9bdbe98b1dff1
- Mesa revision: a0826191678c62200915f421bc752305467b7c63
- Host Metal core SHA256: 9de3ab3cd0969518ff97e6c5b078ee1d3da5e837966f596ccbc5937a36090f62
- UMD SHA256: 9964BC88335B60B7E94E754DD5B602351336AC3F24F59E525109F0CA7EAB5BCD
- Media Foundation transform SHA256: B44A85FFEE70323D8F4C07ECC4972912A084E1527167329624E99355649071A5
- Development package SHA256: 2a57f8aa131d4ca978c480e5d391984954ba8dddb931c96debd0c4fc767a0f36
- Microsoft test DLL SHA256: MFTDVisVal_Taef.dll 6B44EBC613CC3C2BAC45E0A50B64485C320F11692D2FE30A3ACEE5B9DFA5661A; D3DConf_12_Video.dll 101EBF3D76A821839B9D644EB9B29479AFE3C51AD14C0C4117DC93EDFD9547ED.

| Selected tests | Passed | Failed | Skipped | Total |
|---|---:|---:|---:|---:|
| Basic H.264/HEVC encode | 12 | 0 | 0 | 12 |
| Intermediate H.264/HEVC encode | 14 | 0 | 0 | 14 |
| Advanced H.264/HEVC encode and dynamic properties | 12 | 1 | 0 | 13 |
| Native D3D12 video cases | 45 | 3 | 33 | 81 |

The encoder property-focused result is 38/39. Both property enumeration cases (1205 and 1211) and all four dynamic media-type cases passed. The H.264 fixed-QP case (1604) exercised the requested native quantizer. Case 1605 requests three temporal layers, reports that temporal-layer support is unavailable, and then fails an ICodecAPI layer-selection call with 0x80070057. Optional checks bypassed by the Microsoft tests are not evidence of support for those optional properties. In particular, three-layer temporal encoding, explicit LTR selection, nonzero B-frame counts and configurable slice control are not established by these results.

The native D3D12 list counts principal named cases, not TAEF leak-test and setup subgroups. The raw TAEF summary is 142 passed, 3 failed, 33 skipped (178 entries). D3D12 hardware encoding is not exposed; encoding is implemented through the hardware MFT. The 81 selected cases do not constitute full HLK certification.

### Encoder property-focused cases

| Microsoft test | Codec | Result | Description |
|---|---|---|---|
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1200` | H264 | Passed | H264 Basic Encode Test #1200 - 1080p encode using quality rate control, high profile, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1201` | H264 | Passed | H264 Basic Encode Test #1201 - 720p encode using quality rate control, main profile, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1202` | H264 | Passed | H264 Basic Encode Test #1202 - 240p encode using VBR rate control @ 500 kbps, base profile, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1203` | H264 | Passed | H264 Basic Encode Test #1203 - 720p encode using CBR rate control @ 6 mbps, main profile, GOP 90 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1204` | H264 | Passed | H264 Basic Encode Test #1204 - 480p encode using CBR rate control @ 1 mbps, main profile, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1205` | H264 | Passed | H264 Basic Encode Test #1205 - Check GetParameterRange and GetParameterValues |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1206` | HEVC | Passed | H265 Basic Encode Test #1206 - 1080p encode using quality rate control, main profile, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1207` | HEVC | Passed | H265 Basic Encode Test #1207 - 720p encode using quality rate control, main profile, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1208` | HEVC | Passed | H265 Basic Encode Test #1208 - 240p encode using VBR rate control @ 500 kbps, main profile, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1209` | HEVC | Passed | H265 Basic Encode Test #1209 - 720p encode using CBR rate control @ 6 mbps, main profile, GOP 90 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1210` | HEVC | Passed | H265 Basic Encode Test #1210 - 480p encode using CBR rate control @ 1 mbps, main profile, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1211` | HEVC | Passed | H265 Basic Encode Test #1211 - Check GetParameterRange and GetParameterValues |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1400` | H264 | Passed | H264 Intermediate Encode Test #1400 - 1080p encode using quality rate control, constrainedhigh profile, cabac, low latency, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1401` | H264 | Passed | H264 Intermediate Encode Test #1401 - 1080p encode using CBR @ 10 mbps, constrainedbase profile, low latency, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1402` | H264 | Passed | H264 Intermediate Encode Test #1402 - 720p encode using CBR rate control @ 5 mbps, constrainedhigh profile, cabac, low latency, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1403` | H264 | Passed | H264 Intermediate Encode Test #1403 - 720p encode using vbr rate control @ 6 mbps, high profile, cabac, 2 b frames, GOP 90 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1404` | H264 | Passed | H264 Intermediate Encode Test #1404 - 1080p encode using PeakVBR rate control @ 8 mbps, main profile, 1 b frame, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1405` | HEVC | Passed | H265 Intermediate Encode Test #1405 - 1080p encode using quality rate control, main profile, low latency, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1406` | HEVC | Passed | H265 Intermediate Encode Test #1406 - 1080p encode using CBR @ 10 mbps, main profile, low latency, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1407` | HEVC | Passed | H265 Intermediate Encode Test #1407 - 720p encode using CBR rate control @ 5 mbps, main profile, low latency, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1408` | HEVC | Passed | H265 Intermediate Encode Test #1408 - 720p encode using vbr rate control @ 6 mbps, main profile, 2 b frames, GOP 90 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1409` | HEVC | Passed | H265 Intermediate Encode Test #1409 - 1080p encode using PeakVBR rate control @ 8 mbps, main profile, 1 b frame, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1410` | HEVC | Passed | H265 Intermediate Encode Test #1410 - 1080p encode using quality rate control, main profile, low latency, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1411` | HEVC | Passed | H265 Intermediate Encode Test #1411 - 2160p HDR encode using PeakVBR rate control @ 18 mbps, main10 profile, 0 b frame, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1412` | HEVC | Passed | H265 Intermediate Encode Test #1412 - HDR encode using quality rate control,low latency, main10 profile, GOP 30 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1413` | HEVC | Passed | H265 Intermediate Encode Test #1413 - 4K 10 bit encode encode using CBR rate control @ 5 mbps, low latency, GOP 60 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1600` | H264 | Passed | H264 Advanced Encode Test # 1600 - Dynamic Type Test - Change every frame |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1601` | H264 | Passed | H264 Advanced Encode Test # 1601 - Dynamic Type Test - Change every 30 frames |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1602` | H264 | Passed | H264 Slice Control (Mode 2) Test #1602 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1603` | H264 | Passed | H264 Slice Control (Mode 0) Test #1603 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1604` | H264 | Passed | H264 EncodeQP Test #1604 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1605` | H264 | Failed | H264 Slice Control (Mode 1) + Static Temporal Layer + GOP Adjustment Test #1605 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1606` | H264 | Passed | H264 Dynamic Temporal Layer Test #1606 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1607` | H264 | Passed | H264 LTR Test #1607 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1608` | H264 | Passed | H264 LTR + Dynamic TL + Max Num ref Frame Test #1608 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1609` | H264 | Passed | H264 LTR + Dynamic TL + Max Num ref Frame Test #1609 |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1610` | HEVC | Passed | H265 Advanced Encode Test # 1610 - Dynamic Type Test - Change every frame |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1611` | HEVC | Passed | H265 Advanced Encode Test # 1611 - Dynamic Type Test - Change every 30 frames |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1612` | HEVC | Passed | H265 Slice Control (Mode 2) Test #1612 |

### Native D3D12 video cases

| Microsoft test | Result |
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

### Additional quality tests

The quality batch is distinct from the property-focused cases. The final build rechecked the two failing H.264 cases: 1502 returned 0x80004001; 1503 crashed in the Microsoft test host with 0xC0000005 in ucrtbase.dll. These are recorded as failures, not assumed to be external to the driver. Other quality results are from the immediately preceding QP-bounds build (MFT SHA256 3917425483A24FF97D76B4B83BCBAC9A0D1EBD0E806831EC83D1BF18BB64C397).

| Microsoft test | Result | Build |
|---|---|---|
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1505` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1506` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1507` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1508` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1513` | Skipped | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1500` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1501` | Passed | QP-bounds build |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1502` | Failed | Final recheck |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1503` | Failed | Final recheck |
| `CMFTDiagVisValTAEF::VisValEncoderWinBlueTest1504` | Skipped | QP-bounds build |

The three remaining native-video failures are the interlaced H.264 decode case and two video marker observation cases. The selected tests do not validate all codec properties for AV1, VP9 or the ProRes profiles; the shared native query path only advertises controls supported by the codec session.
