# vkd3d-proton — complete cleanup-branch qualification results

- Date: 2026-12-07. Apple M5 Max host; freshly installed Windows 11 ARM64 VM (16 GiB RAM, 8 GiB dedicated GPU memory, 2 CPU cores, 400 GB disk). The final test-signed Windows payload was deployed through the normal VM-start agent path.
- Tested AppSandbox source tree fingerprint (SHA256 of Git tree entries excluding reports): 73ad7652c045925d02901909d54988f350ba46d637164d68f39761e8ad797571
- QEMU revision: 901ca4493749bf08d7c6698394b41d8bf3219814
- Mesa revision: a0826191678c62200915f421bc752305467b7c63
- UMD SHA256: 124DBFF22CC9921AD989E33E4D31B13F8F137E4BB252FE43AAE6384094393BC5
- Host Metal core SHA256: aba840db9b7b09c9b70600303fcd4b80994f6d5d95f11d5a86e5fc7bb58b91d0
- QEMU staged SHA256: d6713fedff4d1a673f8d1fabc593b90c31d2b238e6254b4ad1a1326406833ce5
- Development package SHA256: e3e02f88157f3fbc7a12d2969ae9aadb670ae94f27dbb0d5d2be6f5ff8e949af
- Stock test executable SHA256: 88BDD6384E5C38573041B29C7523F88A9CA4F6AEAC0F8DFEB0B1109598CB8BAC
- Stock test inventory SHA256: 6E6A499919A5C5AD44BB7F5A3364DFAC009A04E0820748BA3BD7E366666F6DA8
- Installed virtual display driver SHA256: BC34048FC80F785C0FB1EFC21426BAD95EA03C1873E3407A7A9B388857391822 (from the original fresh-VM development package; unchanged display-driver source).
- Full run: 504/590 verified strict passes. All 504 previously verified passes retained, all 25 existing stock failures unchanged, and no new failures. No targeted recheck was necessary.
- 57,157,910 assertions in the verified strict-pass cases; 583/590 exact kernel image matches, 583/590 corresponding native RPC identities. All 1181 PnP checks healthy, zero native queue retirement failures, no persistent native memory exhaustion.
- These results are for the M5 Max configuration above and do not assert identical conformance on other Apple GPU families.

## Final results

| Classification | Cases |
|---|---:|
| Verified strict passes | 504 |
| Stock test failures | 25 |
| Skip, TODO or empty cases | 55 |
| Unverified UMD/RPC identity | 6 |
| **Total** | **590** |

## Verified strict passes (504)

1. `test_create_device`
2. `test_device_factory`
3. `test_device_factory_create_device`
4. `test_node_count`
5. `test_check_feature_support`
6. `test_format_support`
7. `test_multisample_quality_levels`
8. `test_create_command_allocator`
9. `test_create_command_list`
10. `test_create_command_queue`
11. `test_create_command_signature`
12. `test_create_committed_resource`
13. `test_create_heap`
14. `test_create_placed_resource`
15. `test_create_placed_resource_size`
16. `test_create_reserved_resource`
17. `test_create_descriptor_heap`
18. `test_create_sampler`
19. `test_create_sampler2`
20. `test_create_unordered_access_view`
21. `test_create_root_signature`
22. `test_root_signature_limits`
23. `test_create_compute_pipeline_state`
24. `test_create_graphics_pipeline_state`
25. `test_create_pipeline_state`
26. `test_create_fence`
27. `test_object_interface`
28. `test_object_interface_null_cases`
29. `test_multithread_private_data`
30. `test_reset_command_allocator`
31. `test_cpu_signal_fence`
32. `test_gpu_signal_fence`
33. `test_multithread_fence_wait`
34. `test_multithread_fence_wait_duplicate_handle`
35. `test_fence_values`
36. `test_fence_pending_signal_cpu_rewind_plain`
37. `test_fence_ping_pong_deadlock_stress_plain`
38. `test_fence_signal_availability_plain`
39. `test_fence_pending_signal_cpu_rewind_shared`
40. `test_fence_ping_pong_deadlock_stress_shared`
41. `test_fence_signal_availability_shared`
42. `test_fence_signal_ordering_raced_signal`
43. `test_fence_signal_ordering_raced_signal_shared`
44. `test_clear_depth_stencil_view`
45. `test_clear_render_target_view`
46. `test_clear_render_target_view_extreme_values`
47. `test_clear_uav_extreme_values`
48. `test_clear_unordered_access_view_image`
49. `test_set_render_targets`
50. `test_draw_instanced`
51. `test_draw_indexed_instanced`
52. `test_draw_no_descriptor_bindings`
53. `test_multiple_render_targets`
54. `test_unknown_rtv_format`
55. `test_unknown_dsv_format`
56. `test_append_aligned_element`
57. `test_gpu_virtual_address`
58. `test_fragment_coords`
59. `test_fractional_viewports`
60. `test_negative_viewports`
61. `test_scissor`
62. `test_draw_depth_no_ps`
63. `test_draw_depth_only`
64. `test_draw_uav_only`
65. `test_texture_resource_barriers`
66. `test_device_removed_reason`
67. `test_enumerate_meta_commands`
68. `test_map_resource`
69. `test_map_placed_resources`
70. `test_bundle_state_inheritance`
71. `test_shader_instructions_dxil`
72. `test_compute_shader_instructions`
73. `test_discard_instruction`
74. `test_shader_interstage_interface`
75. `test_shader_input_output_components`
76. `test_cs_constant_buffer`
77. `test_constant_buffer_relative_addressing`
78. `test_immediate_constant_buffer_dxbc`
79. `test_immediate_constant_buffer_dxil`
80. `test_root_constants`
81. `test_sample_instructions`
82. `test_texture_ld`
83. `test_gather`
84. `test_gather_c`
85. `test_sample_c_lz`
86. `test_cube_maps`
87. `test_multisample_array_texture`
88. `test_resinfo`
89. `test_srv_component_mapping`
90. `test_descriptor_tables`
91. `test_descriptor_tables_overlapping_bindings`
92. `test_update_root_descriptors`
93. `test_update_descriptor_tables`
94. `test_update_descriptor_heap_after_closing_command_list`
95. `test_update_compute_descriptor_tables`
96. `test_update_descriptor_tables_after_root_signature_change`
97. `test_copy_descriptors`
98. `test_copy_descriptors_range_sizes`
99. `test_copy_rtv_descriptors`
100. `test_descriptors_visibility`
101. `test_create_null_descriptors`
102. `test_null_cbv`
103. `test_null_srv`
104. `test_null_uav`
105. `test_null_rtv`
106. `test_null_vbv`
107. `test_get_copyable_footprints`
108. `test_depth_clip`
109. `test_depth_stencil_sampling`
110. `test_depth_load`
111. `test_depth_read_only_view`
112. `test_stencil_load`
113. `test_typed_buffer_uav`
114. `test_typed_uav_store`
115. `test_compute_shader_registers`
116. `test_tgsm`
117. `test_uav_load`
118. `test_cs_uav_store`
119. `test_uav_counters`
120. `test_uav_counter_null_behavior_dxbc`
121. `test_uav_counter_null_behavior_dxil`
122. `test_decrement_uav_counter`
123. `test_atomic_instructions_dxbc`
124. `test_atomic_instructions_dxil`
125. `test_buffer_srv`
126. `test_create_query_heap`
127. `test_query_timestamp`
128. `test_query_timestamp_write_after_read`
129. `test_query_pipeline_statistics`
130. `test_query_occlusion`
131. `test_resolve_non_issued_query_data`
132. `test_resolve_query_data_in_different_command_list`
133. `test_resolve_query_data_in_reordered_command_list`
134. `test_execute_indirect`
135. `test_execute_indirect_state_predication`
136. `test_execute_indirect_state_tier_11`
137. `test_execute_indirect_multi_dispatch`
138. `test_execute_indirect_multi_dispatch_root_constants`
139. `test_execute_indirect_multi_dispatch_root_descriptors`
140. `test_execute_indirect_state_vbo_offsets`
141. `test_dispatch_zero_thread_groups`
142. `test_dispatch_huge_groups`
143. `test_unaligned_vertex_stride`
144. `test_zero_vertex_stride`
145. `test_instance_id_dxbc`
146. `test_instance_id_dxil`
147. `test_vertex_id_dxbc`
148. `test_vertex_id_dxil`
149. `test_copy_texture`
150. `test_copy_texture_ds_edge_cases`
151. `test_copy_texture_buffer`
152. `test_copy_texture_bc_rgba`
153. `test_copy_buffer_texture_bc_rgba`
154. `test_copy_texture_mismatch_format`
155. `test_copy_buffer_texture`
156. `test_copy_block_compressed_texture`
157. `test_copy_buffer_overlap`
158. `test_separate_bindings`
159. `test_face_culling_dxbc`
160. `test_face_culling_dxil`
161. `test_multithread_command_queue_exec`
162. `test_geometry_shader_dxbc`
163. `test_geometry_shader_dxil`
164. `test_layered_rendering_dxbc`
165. `test_layered_rendering_dxil`
166. `test_ps_layer_dxbc`
167. `test_ps_layer_dxil`
168. `test_quad_tessellation_dxbc`
169. `test_quad_tessellation_dxil`
170. `test_quad_tessellation_wrong_input_count_dxbc`
171. `test_quad_tessellation_wrong_input_count_dxil`
172. `test_tessellation_dcl_index_range_dxbc`
173. `test_tessellation_dcl_index_range_dxil`
174. `test_tessellation_dcl_index_range_complex_dxbc`
175. `test_tessellation_dcl_index_range_complex_dxil`
176. `test_hull_shader_vertex_input_patch_constant_phase`
177. `test_hull_shader_control_point_phase_dxbc`
178. `test_hull_shader_control_point_phase_dxil`
179. `test_hull_shader_fork_phase_dxbc`
180. `test_hull_shader_fork_phase_dxil`
181. `test_tessellation_read_tesslevel`
182. `test_line_tessellation_dxbc`
183. `test_line_tessellation_dxil`
184. `test_tessellation_primitive_id`
185. `test_render_a8_dxbc`
186. `test_render_a8_dxil`
187. `test_cpu_descriptors_lifetime`
188. `test_clip_distance_dxbc`
189. `test_clip_distance_dxil`
190. `test_combined_clip_and_cull_distances_dxbc`
191. `test_combined_clip_and_cull_distances_dxil`
192. `test_resource_allocation_info`
193. `test_suballocate_small_textures`
194. `test_suballocate_va_alignment`
195. `test_command_list_initial_pipeline_state`
196. `test_blend_factor`
197. `test_dual_source_blending_dxbc`
198. `test_dual_source_blending_dxil`
199. `test_multisample_rendering`
200. `test_multisample_resolve`
201. `test_multisample_resolve_formats`
202. `test_multisample_resolve_strongly_typed`
203. `test_sample_mask_dxbc`
204. `test_sample_mask_dxil`
205. `test_coverage_dxbc`
206. `test_coverage_dxil`
207. `test_shader_get_render_target_sample_count_dxbc`
208. `test_shader_get_render_target_sample_count_dxil`
209. `test_shader_sample_position_dxbc`
210. `test_shader_sample_position_dxil`
211. `test_shader_eval_attribute_dxbc`
212. `test_shader_eval_attribute_dxil`
213. `test_primitive_restart`
214. `test_index_buffer_edge_case_stream_output`
215. `test_vertex_shader_stream_output_dxbc`
216. `test_vertex_shader_stream_output_dxil`
217. `test_primitive_restart_list_topology_stream_output`
218. `test_read_write_subresource`
219. `test_queue_wait`
220. `test_graphics_compute_queue_synchronization`
221. `test_early_depth_stencil_tests`
222. `test_conditional_rendering`
223. `test_bufinfo_instruction_dxbc`
224. `test_bufinfo_instruction_dxil`
225. `test_write_buffer_immediate`
226. `test_register_space_sm51`
227. `test_register_space_dxil`
228. `test_constant_buffer_sm51`
229. `test_constant_buffer_dxil`
230. `test_bindless_srv_sm51`
231. `test_bindless_srv_dxil`
232. `test_bindless_full_root_parameters_sm51`
233. `test_bindless_samplers_sm51`
234. `test_bindless_samplers_dxil`
235. `test_bindless_cbv_sm51`
236. `test_bindless_cbv_dxil`
237. `test_bindless_uav_sm51`
238. `test_bindless_uav_dxil`
239. `test_bindless_uav_counter_sm51`
240. `test_bindless_uav_counter_dxil`
241. `test_bindless_bufinfo_sm51`
242. `test_bindless_bufinfo_dxil`
243. `test_bindless_heap_sm66`
244. `test_bindless_heap_sm66_uav_counter`
245. `test_stencil_export_dxbc`
246. `test_stencil_export_dxil`
247. `test_raytracing`
248. `test_update_tile_mappings_remap_vmem`
249. `test_update_tile_mappings_remap_smem`
250. `test_sampler_border_color`
251. `test_copy_tiles`
252. `test_buffer_feedback_instructions_sm51`
253. `test_buffer_feedback_instructions_dxil`
254. `test_texture_feedback_instructions_sm51`
255. `test_texture_feedback_instructions_dxil`
256. `test_aliasing_barrier`
257. `test_discard_resource`
258. `test_clock_calibration`
259. `test_get_cached_blob`
260. `test_pipeline_library`
261. `test_buffers_oob_behavior_dxbc`
262. `test_buffers_oob_behavior_dxil`
263. `test_buffers_oob_behavior_vectorized_byte_address`
264. `test_buffers_oob_behavior_vectorized_structured_16bit`
265. `test_typed_buffers_many_objects_dxbc`
266. `test_typed_buffers_many_objects_dxil`
267. `test_create_pipeline_with_null_root_signature`
268. `test_undefined_read_typed_buffer_as_untyped_simple_dxbc`
269. `test_undefined_read_typed_buffer_as_untyped_simple_dxil`
270. `test_undefined_structured_raw_alias_dxbc`
271. `test_undefined_structured_raw_alias_dxil`
272. `test_undefined_structured_raw_read_typed_dxbc`
273. `test_undefined_structured_raw_read_typed_dxil`
274. `test_undefined_typed_read_structured_raw_dxbc`
275. `test_undefined_typed_read_structured_raw_dxil`
276. `test_virtual_queries`
277. `test_stress_suballocation`
278. `test_stress_suballocation_multithread`
279. `test_stress_suballocation_rebar`
280. `test_placed_image_alignment`
281. `test_root_parameter_preservation`
282. `test_cbv_hoisting_sm51`
283. `test_cbv_hoisting_dxil`
284. `test_write_watch`
285. `test_root_signature_priority`
286. `test_missing_bindings_root_signature`
287. `test_mismatching_pso_stages`
288. `test_null_descriptor_mismatch_type`
289. `test_vbv_stride_edge_cases`
290. `test_view_min_lod`
291. `test_sv_barycentric`
292. `test_shader_fp16`
293. `test_shader_sm62_denorm`
294. `test_shader_sm64_packed`
295. `test_shader_sm66_packed`
296. `test_shader_sm65_wave_intrinsics`
297. `test_shader_sm66_quad_op_semantics`
298. `test_shader_sm66_compute_derivatives`
299. `test_shader_sm66_64bit_atomics`
300. `test_shader_sm66_is_helper_lane`
301. `test_get_copyable_footprints_planar`
302. `test_depth_stencil_test_no_dsv`
303. `test_depth_stencil_layout_tracking`
304. `test_copy_buffer_to_depth_stencil`
305. `test_map_texture_validation`
306. `test_read_write_subresource_2d`
307. `test_read_subresource_rt`
308. `test_integer_blending_pipeline_state`
309. `test_discard_resource_uav`
310. `test_unbound_rtv_rendering`
311. `test_raytracing_local_rs_static_sampler`
312. `test_raytracing_local_rs_static_sampler_collection`
313. `test_raytracing_object_assignment_ignore_default`
314. `test_rayquery_root_desc`
315. `test_raytracing_multi_global_rs`
316. `test_typed_srv_uav_cast`
317. `test_typed_srv_cast_clear`
318. `test_aliasing_barrier_edge_cases`
319. `test_mesh_shader_create_pipeline`
320. `test_mesh_shader_rendering`
321. `test_mesh_shader_execute_indirect`
322. `test_mesh_shader_execute_indirect_state`
323. `test_amplification_shader`
324. `test_amplification_shader_execute_indirect_state`
325. `test_advanced_cbv_layout`
326. `test_shader_waveop_maximal_convergence`
327. `test_uav_3d_sliced_view`
328. `test_pipeline_no_ps_nonzero_rts`
329. `test_raytracing_no_global_root_signature`
330. `test_raytracing_missing_required_objects`
331. `test_raytracing_reject_duplicate_objects`
332. `test_raytracing_embedded_subobjects`
333. `test_raytracing_default_association_tiebreak`
334. `test_raytracing_collection_identifiers`
335. `test_raytracing_root_signature_from_subobject`
336. `test_raytracing_deferred_compilation`
337. `test_raytracing_mismatch_global_rs_link`
338. `test_raytracing_null_rtas`
339. `test_raytracing_huge_dispatch`
340. `test_fence_wait_robustness`
341. `test_fence_wait_robustness_shared`
342. `test_fence_wait_multiple`
343. `test_fence_wait_multiple_shared`
344. `test_root_signature_empty_blob`
345. `test_sparse_buffer_memory_lifetime`
346. `test_sparse_depth_stencil_rendering`
347. `test_rendering_no_attachments_layers`
348. `test_memory_model_uav_coherence_thread_group_dxbc`
349. `test_memory_model_uav_coherence_thread_group_dxil`
350. `test_rasterizer_ordered_views_dxbc`
351. `test_rasterizer_ordered_views_dxil`
352. `test_vtable_origins`
353. `test_concurrent_signal_stress`
354. `test_denorm_behavior_dxbc`
355. `test_denorm_behavior_dxil`
356. `test_fp16_rounding_behavior_sm62`
357. `test_fp16_rounding_behavior_legacy`
358. `test_dynamic_depth_stencil_write`
359. `test_reserved_resource_mapping`
360. `test_quad_vote_sm67_compute`
361. `test_sm67_helper_lane_wave_ops`
362. `test_sm67_multi_sample_uav`
363. `test_sm67_sample_cmp_level`
364. `test_sm67_dynamic_texture_offset`
365. `test_sm67_raw_gather`
366. `test_sm67_integer_sampling`
367. `test_enhanced_barrier_castable_formats`
368. `test_enhanced_barrier_castable_formats_buffer`
369. `test_enhanced_barrier_castable_formats_validation`
370. `test_enhanced_barrier_castable_dsv`
371. `test_dstorage_decompression`
372. `test_uninit_root_parameters`
373. `test_enhanced_barrier_buffer_transfer`
374. `test_enhanced_barrier_global_direct_queue_smoke`
375. `test_enhanced_barrier_split_barrier`
376. `test_enhanced_barrier_discard_behavior`
377. `test_enhanced_barrier_subresource`
378. `test_enhanced_barrier_self_copy`
379. `test_instruction_msad_dxbc`
380. `test_instruction_msad_dxil`
381. `test_depth_stencil_front_and_back`
382. `test_topology_triangle_fan`
383. `test_sampler_non_normalized_coordinates`
384. `test_dynamic_depth_bias`
385. `test_dynamic_index_strip_cut`
386. `test_depth_bias_behaviour`
387. `test_line_rasterization`
388. `test_depth_bias_formats`
389. `test_sampler_feedback_resource_creation`
390. `test_sampler_feedback_format_features`
391. `test_sampler_feedback_min_mip_level`
392. `test_sampler_feedback_min_mip_level_array`
393. `test_sampler_feedback_decode_encode_min_mip`
394. `test_sampler_feedback_decode_encode_mip_used`
395. `test_sampler_feedback_mip_used_region_level`
396. `test_sampler_feedback_implicit_lod`
397. `test_sampler_feedback_implicit_lod_bias`
398. `test_sampler_feedback_implicit_lod_aniso`
399. `test_sampler_feedback_npot_used_region`
400. `test_sampler_feedback_npot_min_mip_level`
401. `test_coverage_export_atoc_dxbc`
402. `test_coverage_export_atoc_dxil`
403. `test_renderpass_validation`
404. `test_renderpass_rendering`
405. `test_scissor_clamping`
406. `test_mismatching_rtv_dsv_size`
407. `test_view_instancing`
408. `test_view_instancing_indirect_state`
409. `test_shader_io_mismatch`
410. `test_workgraph_basic`
411. `test_workgraph_broadcast_input`
412. `test_workgraph_thread_input`
413. `test_workgraph_coalesced_input`
414. `test_workgraph_two_level_broadcast`
415. `test_workgraph_two_level_empty`
416. `test_workgraph_basic_recursion`
417. `test_workgraph_cross_group_sharing`
418. `test_workgraph_shared_inputs`
419. `test_workgraph_local_root_signature`
420. `test_sm68_draw_parameters`
421. `test_sm68_sample_cmp_bias_grad`
422. `test_planar_video_formats`
423. `test_vkd3d_out_of_band_interop`
424. `test_large_texel_buffer_view`
425. `test_destruction_notifier_callback`
426. `test_destruction_notifier_interfaces`
427. `test_sparse_default_mapping`
428. `test_varying_nointerpolation_mixed_type_dxbc`
429. `test_varying_nointerpolation_mixed_type_dxil`
430. `test_gs_topology_mismatch_dxbc`
431. `test_gs_topology_mismatch_dxil`
432. `test_sm67_helper_lane_only_wave_ops`
433. `test_srgb_unorm_mismatch_usage_aliasing`
434. `test_large_heap`
435. `test_tex2d_array_reinterpretation_sm51`
436. `test_tex2d_array_reinterpretation_dxil`
437. `test_tex1d_array_reinterpretation_sm51`
438. `test_tex1d_array_reinterpretation_dxil`
439. `test_rwtex2d_array_reinterpretation_sm51`
440. `test_rwtex2d_array_reinterpretation_dxil`
441. `test_rwtex1d_array_reinterpretation_sm51`
442. `test_rwtex1d_array_reinterpretation_dxil`
443. `test_vs_instance_input_nonuniform_workarounds`
444. `test_rgb9e5_rendering`
445. `test_derivative_hoisting_dxbc`
446. `test_derivative_hoisting_dxil`
447. `test_null_descriptor_resinfo_dxbc`
448. `test_null_descriptor_resinfo_dxil`
449. `test_placed_msaa_alignments`
450. `test_custom_border_color_limits`
451. `test_custom_border_color_limits_compute`
452. `test_custom_border_color_srgb`
453. `test_large_buffer_descriptors`
454. `test_uav_clear_exhaustive_descriptors`
455. `test_resolve_image_exhaustive_descriptors`
456. `test_root_constant_indexing_dxil`
457. `test_root_constant_indexing_dxbc`
458. `test_clear_uav_mismatch_heap`
459. `test_copy_batch`
460. `test_resolve_batch`
461. `test_resolve_subresource_depth`
462. `test_copy_subresource_depth_stencil_batch`
463. `test_unused_attachments_mix_and_match`
464. `test_deferred_clears`
465. `test_deferred_clears_dsv_layout`
466. `test_render_pass_suspend_resume_opts_enabled`
467. `test_render_pass_suspend_resume_opts_inline_clears`
468. `test_render_pass_suspend_resume_opts_disabled`
469. `test_descriptor_range_validation`
470. `test_primitive_id_read_tess_geom`
471. `test_buffer_rtv_dsv_usage`
472. `test_graphics_queue_buffer`
473. `test_graphics_queue_buffer_image`
474. `test_graphics_queue_render_target`
475. `test_graphics_queue_depth_stencil`
476. `test_graphics_queue_render_target_msaa`
477. `test_graphics_queue_depth_stencil_msaa`
478. `test_compute_queue_buffer`
479. `test_compute_queue_buffer_image`
480. `test_compute_queue_render_target`
481. `test_compute_queue_depth_stencil`
482. `test_compute_queue_render_target_msaa`
483. `test_compute_queue_depth_stencil_msaa`
484. `test_copy_queue_buffer`
485. `test_copy_queue_buffer_image`
486. `test_copy_queue_render_target`
487. `test_copy_queue_depth_stencil`
488. `test_copy_queue_render_target_msaa`
489. `test_copy_queue_depth_stencil_msaa`
490. `test_sample_shading_coverage_mask`
491. `test_render_target_support_validation`
492. `test_descriptor_heap_broken_table_va`
493. `test_resource_retain_workaround`
494. `test_byte_buffer_addressing_wrap`
495. `test_structured_buffer_addressing_wrap`
496. `test_fp_truncate_roundtrips`
497. `test_raytracing_create_root_signature_from_subobject`
498. `test_r16_texel_buffer_atomic`
499. `test_copy_texture_buffer_d24`
500. `test_descriptor_hoisting_root_descriptor`
501. `test_uninitialized_pixel_output_dxbc`
502. `test_uninitialized_pixel_output_dxil`
503. `test_misaligned_root_desc_dxbc`
504. `test_misaligned_root_desc_dxil`

## Stock test failures (25)

1. `test_device_configuration`
2. `test_clear_unordered_access_view_buffer`
3. `test_shader_instructions`
4. `test_execute_indirect_state`
5. `test_nop_tessellation_shaders`
6. `test_quad_tessellation_wrong_pso_topology_dxbc`
7. `test_quad_tessellation_wrong_pso_topology_dxil`
8. `test_suballocate_small_textures_size`
9. `test_open_heap_from_address`
10. `test_undefined_descriptor_heap_mismatch_types`
11. `test_stress_fallback_render_target_allocation_device`
12. `test_rayquery_root_table`
13. `test_renderpass_resolve_suspend_resume`
14. `test_root_signature_embedded`
15. `test_raytracing_acceleration_structure_validation`
16. `test_placed_msaa_alignment_workaround`
17. `test_use_before_alloc_stress`
18. `test_static_sampler_dynamic_index`
19. `test_misc_agility_sdk_feature_checks`
20. `test_query_heap_cpu_resolve_timestamp`
21. `test_query_heap_cpu_resolve_occlusion`
22. `test_conservative_ssbo_vectorization_dxbc_heap_desc`
23. `test_conservative_ssbo_vectorization_dxbc_root_desc`
24. `test_conservative_ssbo_vectorization_dxil_heap_desc`
25. `test_conservative_ssbo_vectorization_dxil_root_desc`

## Skip, TODO or empty cases (55)

1. `test_fence_signal_order_deadlock_stress_plain`
2. `test_fence_signal_order_deadlock_stress_shared`
3. `test_get_resource_tiling`
4. `test_update_tile_mappings`
5. `test_vrs`
6. `test_vrs_dxil`
7. `test_vrs_image`
8. `test_vrs_depth_write_dxbc`
9. `test_vrs_depth_write_dxil`
10. `test_vrs_clip_distance`
11. `test_vrs_sample_mask`
12. `test_conservative_rasterization_dxbc`
13. `test_conservative_rasterization_dxil`
14. `test_shader_sm66_wave_size`
15. `test_root_descriptor_offset_sign`
16. `test_raytracing_opacity_micro_map`
17. `test_raytracing_opacity_micro_map_ray_query`
18. `test_uav_robustness_oob_structure_element_dxbc`
19. `test_uav_robustness_oob_structure_element_dxil`
20. `test_sampler_feedback_grad`
21. `test_sampler_rounding`
22. `test_sm68_wave_size_range`
23. `test_vkd3d_dxvk_cmdbuf_interop`
24. `test_divergent_buffer_index_varying`
25. `test_wmma_matmul`
26. `test_wmma_fp8_fp32_conversions`
27. `test_wmma_fp32_fp8_conversions`
28. `test_wmma_fp32_fp8_special_conversions`
29. `test_wmma_matrix_length`
30. `test_wmma_extract_insert`
31. `test_wmma_lds_transpose`
32. `test_wmma_lds_layout`
33. `test_wmma_copy_transpose`
34. `test_wmma_alloca`
35. `test_wmma_multi_matmul`
36. `test_wmma_layout_assumptions`
37. `test_wmma_special_conversions`
38. `test_wmma_element_wise`
39. `test_ags_float8_conversion`
40. `test_heap_non_zeroed_behavior_stress`
41. `test_committed_non_zeroed_behavior_stress`
42. `test_tight_resource_alignment`
43. `test_nvx_cubin`
44. `test_buffer_descriptor_byte_offset`
45. `test_raytracing_collection_handle_invariance`
46. `test_copy_block_spam`
47. `test_sm69_fp16_isspecial`
48. `test_sm69_long_vector_storage`
49. `test_sm69_long_vector_intrinsics`
50. `test_sm69_long_vector_waveops`
51. `test_sm69_long_vector_load_store_heap_desc`
52. `test_sm69_long_vector_load_store_root_desc`
53. `test_shader_execution_reordering_basic`
54. `test_shader_execution_reordering_trace`
55. `test_shader_execution_reordering_ray_query`

## Unverified UMD/RPC identity (6)

1. `test_sdk_configuration_creation`
2. `test_sdk_configuration_set_sdk_path`
3. `test_sdk_configuration1`
4. `test_device_factory_creation`
5. `test_root_signature_byte_code`
6. `test_root_signature_byte_code2`

## Video-property integration regression run — 2026-12-08

- Apple M5 Max; Windows 11 ARM64, 10 CPU cores, 16 GiB system RAM, 8 GiB dedicated GPU memory. Normal VM-start deployment.
- Tested source tree fingerprint excluding reports: 98e652f36e6ebadc02beb3f9ce305d65c21c0ed2620a4aa7a8922f2e3b9c23f0
- QEMU revision: 95bb2501a7c688d8d81d1f3899f9bdbe98b1dff1
- Mesa revision: a0826191678c62200915f421bc752305467b7c63
- UMD SHA256: 9964BC88335B60B7E94E754DD5B602351336AC3F24F59E525109F0CA7EAB5BCD
- Host Metal core SHA256: 9de3ab3cd0969518ff97e6c5b078ee1d3da5e837966f596ccbc5937a36090f62
- QEMU staged SHA256: bd7a6b0b4e32955ec2f79d9f13019b48f94b4237471ef1321532d2e22c58194c
- Development package SHA256: 2a57f8aa131d4ca978c480e5d391984954ba8dddb931c96debd0c4fc767a0f36
- Stock executable and inventory SHA256 unchanged from the preceding qualification.
- All 590 cases completed, 583 exact kernel-image/native RPC matches, 1181 healthy PnP checks, zero native queue retirement failures and no persistent native memory exhaustion.
- 57,114,793 assertions in strict-pass cases; 501/590 strict passes. All 499 prior strict passes retained; recovered `test_cpu_signal_fence` and `test_large_heap`.

| Classification | Cases |
|---|---:|
| Verified strict passes | 501 |
| Stock test failures | 29 |
| Skip, TODO or empty | 55 |
| Unverified UMD/RPC identity | 5 |
| **Total** | **590** |

### Historical 504-pass comparison

The three historically passing cases that no longer pass are listed below. The old driver and old Metal worker were deployed together to the same Windows installation after the full run, with the exact stock runner and adapter identity checks. The older worker hash is aba840db9b7b09c9b70600303fcd4b80994f6d5d95f11d5a86e5fc7bb58b91d0; the re-signed old UMD hash is 6FE7C0C43067CD080140320F0AFB4E1BB17964110B17D443615A5AC3B864C079. All four comparison processes loaded that UMD and opened native GPU RPC connections. Device creation passed. All three disputed cases reproduced the same assertions with the old pair. These are runtime-environment differences relative to the historical run, not new video-work regressions. They remain actual failures in the current count.

| Case | Current failure | Old pair failure |
|---|---|---|
| `test_device_factory` | 1 / 19 assertions; tools interface E_NOINTERFACE | 1 / 19; same assertion |
| `test_map_resource` | 2 / 22 assertions; resource map HRESULT and pointer | 2 / 22; same assertions |
| `test_map_texture_validation` | 4 / 55 assertions; tests 11, 12, 13, 15 | 4 / 55; same assertions |

### Complete current results

| Case | Result |
|---|---|
| `test_create_device` | Passed |
| `test_sdk_configuration_creation` | Unverified identity |
| `test_sdk_configuration_set_sdk_path` | Failed |
| `test_sdk_configuration1` | Unverified identity |
| `test_device_factory` | Failed |
| `test_device_factory_creation` | Unverified identity |
| `test_device_factory_create_device` | Passed |
| `test_device_configuration` | Failed |
| `test_node_count` | Passed |
| `test_check_feature_support` | Passed |
| `test_format_support` | Passed |
| `test_multisample_quality_levels` | Passed |
| `test_create_command_allocator` | Passed |
| `test_create_command_list` | Passed |
| `test_create_command_queue` | Passed |
| `test_create_command_signature` | Passed |
| `test_create_committed_resource` | Passed |
| `test_create_heap` | Passed |
| `test_create_placed_resource` | Passed |
| `test_create_placed_resource_size` | Passed |
| `test_create_reserved_resource` | Passed |
| `test_create_descriptor_heap` | Passed |
| `test_create_sampler` | Passed |
| `test_create_sampler2` | Passed |
| `test_create_unordered_access_view` | Passed |
| `test_create_root_signature` | Passed |
| `test_root_signature_limits` | Passed |
| `test_create_compute_pipeline_state` | Passed |
| `test_create_graphics_pipeline_state` | Passed |
| `test_create_pipeline_state` | Passed |
| `test_create_fence` | Passed |
| `test_object_interface` | Passed |
| `test_object_interface_null_cases` | Passed |
| `test_multithread_private_data` | Passed |
| `test_reset_command_allocator` | Passed |
| `test_cpu_signal_fence` | Passed |
| `test_gpu_signal_fence` | Passed |
| `test_multithread_fence_wait` | Passed |
| `test_multithread_fence_wait_duplicate_handle` | Passed |
| `test_fence_values` | Passed |
| `test_fence_pending_signal_cpu_rewind_plain` | Passed |
| `test_fence_ping_pong_deadlock_stress_plain` | Passed |
| `test_fence_signal_order_deadlock_stress_plain` | Skip/TODO/empty |
| `test_fence_signal_availability_plain` | Passed |
| `test_fence_pending_signal_cpu_rewind_shared` | Passed |
| `test_fence_ping_pong_deadlock_stress_shared` | Passed |
| `test_fence_signal_order_deadlock_stress_shared` | Skip/TODO/empty |
| `test_fence_signal_availability_shared` | Passed |
| `test_fence_signal_ordering_raced_signal` | Passed |
| `test_fence_signal_ordering_raced_signal_shared` | Passed |
| `test_clear_depth_stencil_view` | Passed |
| `test_clear_render_target_view` | Passed |
| `test_clear_render_target_view_extreme_values` | Passed |
| `test_clear_uav_extreme_values` | Passed |
| `test_clear_unordered_access_view_buffer` | Failed |
| `test_clear_unordered_access_view_image` | Passed |
| `test_set_render_targets` | Passed |
| `test_draw_instanced` | Passed |
| `test_draw_indexed_instanced` | Passed |
| `test_draw_no_descriptor_bindings` | Passed |
| `test_multiple_render_targets` | Passed |
| `test_unknown_rtv_format` | Passed |
| `test_unknown_dsv_format` | Passed |
| `test_append_aligned_element` | Passed |
| `test_gpu_virtual_address` | Passed |
| `test_fragment_coords` | Passed |
| `test_fractional_viewports` | Passed |
| `test_negative_viewports` | Passed |
| `test_scissor` | Passed |
| `test_draw_depth_no_ps` | Passed |
| `test_draw_depth_only` | Passed |
| `test_draw_uav_only` | Passed |
| `test_texture_resource_barriers` | Passed |
| `test_device_removed_reason` | Passed |
| `test_enumerate_meta_commands` | Passed |
| `test_map_resource` | Failed |
| `test_map_placed_resources` | Passed |
| `test_bundle_state_inheritance` | Passed |
| `test_shader_instructions` | Failed |
| `test_shader_instructions_dxil` | Passed |
| `test_compute_shader_instructions` | Passed |
| `test_discard_instruction` | Passed |
| `test_shader_interstage_interface` | Passed |
| `test_shader_input_output_components` | Passed |
| `test_root_signature_byte_code` | Unverified identity |
| `test_root_signature_byte_code2` | Unverified identity |
| `test_cs_constant_buffer` | Passed |
| `test_constant_buffer_relative_addressing` | Passed |
| `test_immediate_constant_buffer_dxbc` | Passed |
| `test_immediate_constant_buffer_dxil` | Passed |
| `test_root_constants` | Passed |
| `test_sample_instructions` | Passed |
| `test_texture_ld` | Passed |
| `test_gather` | Passed |
| `test_gather_c` | Passed |
| `test_sample_c_lz` | Passed |
| `test_cube_maps` | Passed |
| `test_multisample_array_texture` | Passed |
| `test_resinfo` | Passed |
| `test_srv_component_mapping` | Passed |
| `test_descriptor_tables` | Passed |
| `test_descriptor_tables_overlapping_bindings` | Passed |
| `test_update_root_descriptors` | Passed |
| `test_update_descriptor_tables` | Passed |
| `test_update_descriptor_heap_after_closing_command_list` | Passed |
| `test_update_compute_descriptor_tables` | Passed |
| `test_update_descriptor_tables_after_root_signature_change` | Passed |
| `test_copy_descriptors` | Passed |
| `test_copy_descriptors_range_sizes` | Passed |
| `test_copy_rtv_descriptors` | Passed |
| `test_descriptors_visibility` | Passed |
| `test_create_null_descriptors` | Passed |
| `test_null_cbv` | Passed |
| `test_null_srv` | Passed |
| `test_null_uav` | Passed |
| `test_null_rtv` | Passed |
| `test_null_vbv` | Passed |
| `test_get_copyable_footprints` | Passed |
| `test_depth_clip` | Passed |
| `test_depth_stencil_sampling` | Passed |
| `test_depth_load` | Passed |
| `test_depth_read_only_view` | Passed |
| `test_stencil_load` | Passed |
| `test_typed_buffer_uav` | Passed |
| `test_typed_uav_store` | Passed |
| `test_compute_shader_registers` | Passed |
| `test_tgsm` | Passed |
| `test_uav_load` | Passed |
| `test_cs_uav_store` | Passed |
| `test_uav_counters` | Passed |
| `test_uav_counter_null_behavior_dxbc` | Passed |
| `test_uav_counter_null_behavior_dxil` | Passed |
| `test_decrement_uav_counter` | Passed |
| `test_atomic_instructions_dxbc` | Passed |
| `test_atomic_instructions_dxil` | Passed |
| `test_buffer_srv` | Passed |
| `test_create_query_heap` | Passed |
| `test_query_timestamp` | Passed |
| `test_query_timestamp_write_after_read` | Passed |
| `test_query_pipeline_statistics` | Passed |
| `test_query_occlusion` | Passed |
| `test_resolve_non_issued_query_data` | Passed |
| `test_resolve_query_data_in_different_command_list` | Passed |
| `test_resolve_query_data_in_reordered_command_list` | Passed |
| `test_execute_indirect` | Passed |
| `test_execute_indirect_state` | Failed |
| `test_execute_indirect_state_predication` | Passed |
| `test_execute_indirect_state_tier_11` | Passed |
| `test_execute_indirect_multi_dispatch` | Passed |
| `test_execute_indirect_multi_dispatch_root_constants` | Passed |
| `test_execute_indirect_multi_dispatch_root_descriptors` | Passed |
| `test_execute_indirect_state_vbo_offsets` | Passed |
| `test_dispatch_zero_thread_groups` | Passed |
| `test_dispatch_huge_groups` | Passed |
| `test_unaligned_vertex_stride` | Passed |
| `test_zero_vertex_stride` | Passed |
| `test_instance_id_dxbc` | Passed |
| `test_instance_id_dxil` | Passed |
| `test_vertex_id_dxbc` | Passed |
| `test_vertex_id_dxil` | Passed |
| `test_copy_texture` | Passed |
| `test_copy_texture_ds_edge_cases` | Passed |
| `test_copy_texture_buffer` | Passed |
| `test_copy_texture_bc_rgba` | Passed |
| `test_copy_buffer_texture_bc_rgba` | Passed |
| `test_copy_texture_mismatch_format` | Passed |
| `test_copy_buffer_texture` | Passed |
| `test_copy_block_compressed_texture` | Passed |
| `test_copy_buffer_overlap` | Passed |
| `test_separate_bindings` | Passed |
| `test_face_culling_dxbc` | Passed |
| `test_face_culling_dxil` | Passed |
| `test_multithread_command_queue_exec` | Passed |
| `test_geometry_shader_dxbc` | Passed |
| `test_geometry_shader_dxil` | Passed |
| `test_layered_rendering_dxbc` | Passed |
| `test_layered_rendering_dxil` | Passed |
| `test_ps_layer_dxbc` | Passed |
| `test_ps_layer_dxil` | Passed |
| `test_nop_tessellation_shaders` | Failed |
| `test_quad_tessellation_dxbc` | Passed |
| `test_quad_tessellation_dxil` | Passed |
| `test_quad_tessellation_wrong_pso_topology_dxbc` | Failed |
| `test_quad_tessellation_wrong_pso_topology_dxil` | Failed |
| `test_quad_tessellation_wrong_input_count_dxbc` | Passed |
| `test_quad_tessellation_wrong_input_count_dxil` | Passed |
| `test_tessellation_dcl_index_range_dxbc` | Passed |
| `test_tessellation_dcl_index_range_dxil` | Passed |
| `test_tessellation_dcl_index_range_complex_dxbc` | Passed |
| `test_tessellation_dcl_index_range_complex_dxil` | Passed |
| `test_hull_shader_vertex_input_patch_constant_phase` | Passed |
| `test_hull_shader_control_point_phase_dxbc` | Passed |
| `test_hull_shader_control_point_phase_dxil` | Passed |
| `test_hull_shader_fork_phase_dxbc` | Passed |
| `test_hull_shader_fork_phase_dxil` | Passed |
| `test_tessellation_read_tesslevel` | Passed |
| `test_line_tessellation_dxbc` | Passed |
| `test_line_tessellation_dxil` | Passed |
| `test_tessellation_primitive_id` | Passed |
| `test_render_a8_dxbc` | Passed |
| `test_render_a8_dxil` | Passed |
| `test_cpu_descriptors_lifetime` | Passed |
| `test_clip_distance_dxbc` | Passed |
| `test_clip_distance_dxil` | Passed |
| `test_combined_clip_and_cull_distances_dxbc` | Passed |
| `test_combined_clip_and_cull_distances_dxil` | Passed |
| `test_resource_allocation_info` | Passed |
| `test_suballocate_small_textures` | Passed |
| `test_suballocate_small_textures_size` | Failed |
| `test_suballocate_va_alignment` | Passed |
| `test_command_list_initial_pipeline_state` | Passed |
| `test_blend_factor` | Passed |
| `test_dual_source_blending_dxbc` | Passed |
| `test_dual_source_blending_dxil` | Passed |
| `test_multisample_rendering` | Passed |
| `test_multisample_resolve` | Passed |
| `test_multisample_resolve_formats` | Passed |
| `test_multisample_resolve_strongly_typed` | Passed |
| `test_sample_mask_dxbc` | Passed |
| `test_sample_mask_dxil` | Passed |
| `test_coverage_dxbc` | Passed |
| `test_coverage_dxil` | Passed |
| `test_shader_get_render_target_sample_count_dxbc` | Passed |
| `test_shader_get_render_target_sample_count_dxil` | Passed |
| `test_shader_sample_position_dxbc` | Passed |
| `test_shader_sample_position_dxil` | Passed |
| `test_shader_eval_attribute_dxbc` | Passed |
| `test_shader_eval_attribute_dxil` | Passed |
| `test_primitive_restart` | Passed |
| `test_index_buffer_edge_case_stream_output` | Passed |
| `test_vertex_shader_stream_output_dxbc` | Passed |
| `test_vertex_shader_stream_output_dxil` | Passed |
| `test_primitive_restart_list_topology_stream_output` | Passed |
| `test_read_write_subresource` | Passed |
| `test_queue_wait` | Passed |
| `test_graphics_compute_queue_synchronization` | Passed |
| `test_early_depth_stencil_tests` | Passed |
| `test_conditional_rendering` | Passed |
| `test_bufinfo_instruction_dxbc` | Passed |
| `test_bufinfo_instruction_dxil` | Passed |
| `test_write_buffer_immediate` | Passed |
| `test_register_space_sm51` | Passed |
| `test_register_space_dxil` | Passed |
| `test_constant_buffer_sm51` | Passed |
| `test_constant_buffer_dxil` | Passed |
| `test_bindless_srv_sm51` | Passed |
| `test_bindless_srv_dxil` | Passed |
| `test_bindless_full_root_parameters_sm51` | Passed |
| `test_bindless_samplers_sm51` | Passed |
| `test_bindless_samplers_dxil` | Passed |
| `test_bindless_cbv_sm51` | Passed |
| `test_bindless_cbv_dxil` | Passed |
| `test_bindless_uav_sm51` | Passed |
| `test_bindless_uav_dxil` | Passed |
| `test_bindless_uav_counter_sm51` | Passed |
| `test_bindless_uav_counter_dxil` | Passed |
| `test_bindless_bufinfo_sm51` | Passed |
| `test_bindless_bufinfo_dxil` | Passed |
| `test_bindless_heap_sm66` | Passed |
| `test_bindless_heap_sm66_uav_counter` | Passed |
| `test_stencil_export_dxbc` | Passed |
| `test_stencil_export_dxil` | Passed |
| `test_raytracing` | Passed |
| `test_get_resource_tiling` | Skip/TODO/empty |
| `test_update_tile_mappings` | Skip/TODO/empty |
| `test_update_tile_mappings_remap_vmem` | Passed |
| `test_update_tile_mappings_remap_smem` | Passed |
| `test_sampler_border_color` | Passed |
| `test_copy_tiles` | Passed |
| `test_buffer_feedback_instructions_sm51` | Passed |
| `test_buffer_feedback_instructions_dxil` | Passed |
| `test_texture_feedback_instructions_sm51` | Passed |
| `test_texture_feedback_instructions_dxil` | Passed |
| `test_aliasing_barrier` | Passed |
| `test_discard_resource` | Passed |
| `test_clock_calibration` | Passed |
| `test_open_heap_from_address` | Failed |
| `test_get_cached_blob` | Passed |
| `test_pipeline_library` | Passed |
| `test_buffers_oob_behavior_dxbc` | Passed |
| `test_buffers_oob_behavior_dxil` | Passed |
| `test_buffers_oob_behavior_vectorized_byte_address` | Passed |
| `test_buffers_oob_behavior_vectorized_structured_16bit` | Passed |
| `test_typed_buffers_many_objects_dxbc` | Passed |
| `test_typed_buffers_many_objects_dxil` | Passed |
| `test_create_pipeline_with_null_root_signature` | Passed |
| `test_undefined_read_typed_buffer_as_untyped_simple_dxbc` | Passed |
| `test_undefined_read_typed_buffer_as_untyped_simple_dxil` | Passed |
| `test_undefined_structured_raw_alias_dxbc` | Passed |
| `test_undefined_structured_raw_alias_dxil` | Passed |
| `test_undefined_structured_raw_read_typed_dxbc` | Passed |
| `test_undefined_structured_raw_read_typed_dxil` | Passed |
| `test_undefined_typed_read_structured_raw_dxbc` | Passed |
| `test_undefined_typed_read_structured_raw_dxil` | Passed |
| `test_undefined_descriptor_heap_mismatch_types` | Failed |
| `test_virtual_queries` | Passed |
| `test_vrs` | Skip/TODO/empty |
| `test_vrs_dxil` | Skip/TODO/empty |
| `test_vrs_image` | Skip/TODO/empty |
| `test_vrs_depth_write_dxbc` | Skip/TODO/empty |
| `test_vrs_depth_write_dxil` | Skip/TODO/empty |
| `test_vrs_clip_distance` | Skip/TODO/empty |
| `test_vrs_sample_mask` | Skip/TODO/empty |
| `test_stress_suballocation` | Passed |
| `test_stress_suballocation_multithread` | Passed |
| `test_stress_suballocation_rebar` | Passed |
| `test_stress_fallback_render_target_allocation_device` | Failed |
| `test_placed_image_alignment` | Passed |
| `test_root_parameter_preservation` | Passed |
| `test_cbv_hoisting_sm51` | Passed |
| `test_cbv_hoisting_dxil` | Passed |
| `test_write_watch` | Passed |
| `test_conservative_rasterization_dxbc` | Skip/TODO/empty |
| `test_conservative_rasterization_dxil` | Skip/TODO/empty |
| `test_root_signature_priority` | Passed |
| `test_missing_bindings_root_signature` | Passed |
| `test_mismatching_pso_stages` | Passed |
| `test_null_descriptor_mismatch_type` | Passed |
| `test_vbv_stride_edge_cases` | Passed |
| `test_view_min_lod` | Passed |
| `test_sv_barycentric` | Passed |
| `test_shader_fp16` | Passed |
| `test_shader_sm62_denorm` | Passed |
| `test_shader_sm64_packed` | Passed |
| `test_shader_sm66_packed` | Passed |
| `test_shader_sm65_wave_intrinsics` | Passed |
| `test_shader_sm66_wave_size` | Skip/TODO/empty |
| `test_shader_sm66_quad_op_semantics` | Passed |
| `test_shader_sm66_compute_derivatives` | Passed |
| `test_shader_sm66_64bit_atomics` | Passed |
| `test_shader_sm66_is_helper_lane` | Passed |
| `test_get_copyable_footprints_planar` | Passed |
| `test_depth_stencil_test_no_dsv` | Passed |
| `test_depth_stencil_layout_tracking` | Passed |
| `test_copy_buffer_to_depth_stencil` | Passed |
| `test_map_texture_validation` | Failed |
| `test_read_write_subresource_2d` | Passed |
| `test_read_subresource_rt` | Passed |
| `test_integer_blending_pipeline_state` | Passed |
| `test_discard_resource_uav` | Passed |
| `test_unbound_rtv_rendering` | Passed |
| `test_raytracing_local_rs_static_sampler` | Passed |
| `test_raytracing_local_rs_static_sampler_collection` | Passed |
| `test_raytracing_object_assignment_ignore_default` | Passed |
| `test_rayquery_root_desc` | Passed |
| `test_rayquery_root_table` | Failed |
| `test_raytracing_multi_global_rs` | Passed |
| `test_typed_srv_uav_cast` | Passed |
| `test_typed_srv_cast_clear` | Passed |
| `test_aliasing_barrier_edge_cases` | Passed |
| `test_mesh_shader_create_pipeline` | Passed |
| `test_mesh_shader_rendering` | Passed |
| `test_mesh_shader_execute_indirect` | Passed |
| `test_mesh_shader_execute_indirect_state` | Passed |
| `test_amplification_shader` | Passed |
| `test_amplification_shader_execute_indirect_state` | Passed |
| `test_advanced_cbv_layout` | Passed |
| `test_shader_waveop_maximal_convergence` | Passed |
| `test_uav_3d_sliced_view` | Passed |
| `test_pipeline_no_ps_nonzero_rts` | Passed |
| `test_root_descriptor_offset_sign` | Skip/TODO/empty |
| `test_raytracing_no_global_root_signature` | Passed |
| `test_raytracing_missing_required_objects` | Passed |
| `test_raytracing_reject_duplicate_objects` | Passed |
| `test_raytracing_embedded_subobjects` | Passed |
| `test_raytracing_default_association_tiebreak` | Passed |
| `test_raytracing_collection_identifiers` | Passed |
| `test_raytracing_root_signature_from_subobject` | Passed |
| `test_raytracing_deferred_compilation` | Passed |
| `test_raytracing_mismatch_global_rs_link` | Passed |
| `test_raytracing_null_rtas` | Passed |
| `test_raytracing_opacity_micro_map` | Skip/TODO/empty |
| `test_raytracing_opacity_micro_map_ray_query` | Skip/TODO/empty |
| `test_raytracing_huge_dispatch` | Passed |
| `test_fence_wait_robustness` | Passed |
| `test_fence_wait_robustness_shared` | Passed |
| `test_fence_wait_multiple` | Passed |
| `test_fence_wait_multiple_shared` | Passed |
| `test_root_signature_empty_blob` | Passed |
| `test_sparse_buffer_memory_lifetime` | Passed |
| `test_sparse_depth_stencil_rendering` | Passed |
| `test_rendering_no_attachments_layers` | Passed |
| `test_memory_model_uav_coherence_thread_group_dxbc` | Passed |
| `test_memory_model_uav_coherence_thread_group_dxil` | Passed |
| `test_rasterizer_ordered_views_dxbc` | Passed |
| `test_rasterizer_ordered_views_dxil` | Passed |
| `test_vtable_origins` | Passed |
| `test_concurrent_signal_stress` | Passed |
| `test_uav_robustness_oob_structure_element_dxbc` | Skip/TODO/empty |
| `test_uav_robustness_oob_structure_element_dxil` | Skip/TODO/empty |
| `test_denorm_behavior_dxbc` | Passed |
| `test_denorm_behavior_dxil` | Passed |
| `test_fp16_rounding_behavior_sm62` | Passed |
| `test_fp16_rounding_behavior_legacy` | Passed |
| `test_dynamic_depth_stencil_write` | Passed |
| `test_reserved_resource_mapping` | Passed |
| `test_quad_vote_sm67_compute` | Passed |
| `test_sm67_helper_lane_wave_ops` | Passed |
| `test_sm67_multi_sample_uav` | Passed |
| `test_sm67_sample_cmp_level` | Passed |
| `test_sm67_dynamic_texture_offset` | Passed |
| `test_sm67_raw_gather` | Passed |
| `test_sm67_integer_sampling` | Passed |
| `test_enhanced_barrier_castable_formats` | Passed |
| `test_enhanced_barrier_castable_formats_buffer` | Passed |
| `test_enhanced_barrier_castable_formats_validation` | Passed |
| `test_enhanced_barrier_castable_dsv` | Passed |
| `test_dstorage_decompression` | Passed |
| `test_uninit_root_parameters` | Passed |
| `test_enhanced_barrier_buffer_transfer` | Passed |
| `test_enhanced_barrier_global_direct_queue_smoke` | Passed |
| `test_enhanced_barrier_split_barrier` | Passed |
| `test_enhanced_barrier_discard_behavior` | Passed |
| `test_enhanced_barrier_subresource` | Passed |
| `test_enhanced_barrier_self_copy` | Passed |
| `test_instruction_msad_dxbc` | Passed |
| `test_instruction_msad_dxil` | Passed |
| `test_depth_stencil_front_and_back` | Passed |
| `test_topology_triangle_fan` | Passed |
| `test_sampler_non_normalized_coordinates` | Passed |
| `test_dynamic_depth_bias` | Passed |
| `test_dynamic_index_strip_cut` | Passed |
| `test_depth_bias_behaviour` | Passed |
| `test_line_rasterization` | Passed |
| `test_depth_bias_formats` | Passed |
| `test_sampler_feedback_resource_creation` | Passed |
| `test_sampler_feedback_format_features` | Passed |
| `test_sampler_feedback_min_mip_level` | Passed |
| `test_sampler_feedback_min_mip_level_array` | Passed |
| `test_sampler_feedback_decode_encode_min_mip` | Passed |
| `test_sampler_feedback_decode_encode_mip_used` | Passed |
| `test_sampler_feedback_mip_used_region_level` | Passed |
| `test_sampler_feedback_grad` | Skip/TODO/empty |
| `test_sampler_feedback_implicit_lod` | Passed |
| `test_sampler_feedback_implicit_lod_bias` | Passed |
| `test_sampler_feedback_implicit_lod_aniso` | Passed |
| `test_sampler_feedback_npot_used_region` | Passed |
| `test_sampler_feedback_npot_min_mip_level` | Passed |
| `test_coverage_export_atoc_dxbc` | Passed |
| `test_coverage_export_atoc_dxil` | Passed |
| `test_renderpass_validation` | Passed |
| `test_renderpass_rendering` | Passed |
| `test_renderpass_resolve_suspend_resume` | Failed |
| `test_sampler_rounding` | Skip/TODO/empty |
| `test_scissor_clamping` | Passed |
| `test_mismatching_rtv_dsv_size` | Passed |
| `test_view_instancing` | Passed |
| `test_view_instancing_indirect_state` | Passed |
| `test_shader_io_mismatch` | Passed |
| `test_workgraph_basic` | Passed |
| `test_workgraph_broadcast_input` | Passed |
| `test_workgraph_thread_input` | Passed |
| `test_workgraph_coalesced_input` | Passed |
| `test_workgraph_two_level_broadcast` | Passed |
| `test_workgraph_two_level_empty` | Passed |
| `test_workgraph_basic_recursion` | Passed |
| `test_workgraph_cross_group_sharing` | Passed |
| `test_workgraph_shared_inputs` | Passed |
| `test_workgraph_local_root_signature` | Passed |
| `test_sm68_draw_parameters` | Passed |
| `test_sm68_wave_size_range` | Skip/TODO/empty |
| `test_sm68_sample_cmp_bias_grad` | Passed |
| `test_planar_video_formats` | Passed |
| `test_vkd3d_dxvk_cmdbuf_interop` | Skip/TODO/empty |
| `test_vkd3d_out_of_band_interop` | Passed |
| `test_large_texel_buffer_view` | Passed |
| `test_destruction_notifier_callback` | Passed |
| `test_destruction_notifier_interfaces` | Passed |
| `test_sparse_default_mapping` | Passed |
| `test_varying_nointerpolation_mixed_type_dxbc` | Passed |
| `test_varying_nointerpolation_mixed_type_dxil` | Passed |
| `test_divergent_buffer_index_varying` | Skip/TODO/empty |
| `test_gs_topology_mismatch_dxbc` | Passed |
| `test_gs_topology_mismatch_dxil` | Passed |
| `test_sm67_helper_lane_only_wave_ops` | Passed |
| `test_srgb_unorm_mismatch_usage_aliasing` | Passed |
| `test_large_heap` | Passed |
| `test_wmma_matmul` | Skip/TODO/empty |
| `test_wmma_fp8_fp32_conversions` | Skip/TODO/empty |
| `test_wmma_fp32_fp8_conversions` | Skip/TODO/empty |
| `test_wmma_fp32_fp8_special_conversions` | Skip/TODO/empty |
| `test_wmma_matrix_length` | Skip/TODO/empty |
| `test_wmma_extract_insert` | Skip/TODO/empty |
| `test_wmma_lds_transpose` | Skip/TODO/empty |
| `test_wmma_lds_layout` | Skip/TODO/empty |
| `test_wmma_copy_transpose` | Skip/TODO/empty |
| `test_wmma_alloca` | Skip/TODO/empty |
| `test_wmma_multi_matmul` | Skip/TODO/empty |
| `test_wmma_layout_assumptions` | Skip/TODO/empty |
| `test_wmma_special_conversions` | Skip/TODO/empty |
| `test_wmma_element_wise` | Skip/TODO/empty |
| `test_ags_float8_conversion` | Skip/TODO/empty |
| `test_tex2d_array_reinterpretation_sm51` | Passed |
| `test_tex2d_array_reinterpretation_dxil` | Passed |
| `test_tex1d_array_reinterpretation_sm51` | Passed |
| `test_tex1d_array_reinterpretation_dxil` | Passed |
| `test_rwtex2d_array_reinterpretation_sm51` | Passed |
| `test_rwtex2d_array_reinterpretation_dxil` | Passed |
| `test_rwtex1d_array_reinterpretation_sm51` | Passed |
| `test_rwtex1d_array_reinterpretation_dxil` | Passed |
| `test_heap_non_zeroed_behavior_stress` | Skip/TODO/empty |
| `test_committed_non_zeroed_behavior_stress` | Skip/TODO/empty |
| `test_vs_instance_input_nonuniform_workarounds` | Passed |
| `test_rgb9e5_rendering` | Passed |
| `test_derivative_hoisting_dxbc` | Passed |
| `test_derivative_hoisting_dxil` | Passed |
| `test_null_descriptor_resinfo_dxbc` | Passed |
| `test_null_descriptor_resinfo_dxil` | Passed |
| `test_root_signature_embedded` | Failed |
| `test_tight_resource_alignment` | Skip/TODO/empty |
| `test_raytracing_acceleration_structure_validation` | Failed |
| `test_placed_msaa_alignment_workaround` | Failed |
| `test_placed_msaa_alignments` | Passed |
| `test_custom_border_color_limits` | Passed |
| `test_custom_border_color_limits_compute` | Passed |
| `test_custom_border_color_srgb` | Passed |
| `test_large_buffer_descriptors` | Passed |
| `test_uav_clear_exhaustive_descriptors` | Passed |
| `test_resolve_image_exhaustive_descriptors` | Passed |
| `test_root_constant_indexing_dxil` | Passed |
| `test_root_constant_indexing_dxbc` | Passed |
| `test_nvx_cubin` | Skip/TODO/empty |
| `test_use_before_alloc_stress` | Failed |
| `test_clear_uav_mismatch_heap` | Passed |
| `test_copy_batch` | Passed |
| `test_resolve_batch` | Passed |
| `test_resolve_subresource_depth` | Passed |
| `test_copy_subresource_depth_stencil_batch` | Passed |
| `test_unused_attachments_mix_and_match` | Passed |
| `test_deferred_clears` | Passed |
| `test_deferred_clears_dsv_layout` | Passed |
| `test_render_pass_suspend_resume_opts_enabled` | Passed |
| `test_render_pass_suspend_resume_opts_inline_clears` | Passed |
| `test_render_pass_suspend_resume_opts_disabled` | Passed |
| `test_static_sampler_dynamic_index` | Failed |
| `test_descriptor_range_validation` | Passed |
| `test_primitive_id_read_tess_geom` | Passed |
| `test_buffer_rtv_dsv_usage` | Passed |
| `test_graphics_queue_buffer` | Passed |
| `test_graphics_queue_buffer_image` | Passed |
| `test_graphics_queue_render_target` | Passed |
| `test_graphics_queue_depth_stencil` | Passed |
| `test_graphics_queue_render_target_msaa` | Passed |
| `test_graphics_queue_depth_stencil_msaa` | Passed |
| `test_compute_queue_buffer` | Passed |
| `test_compute_queue_buffer_image` | Passed |
| `test_compute_queue_render_target` | Passed |
| `test_compute_queue_depth_stencil` | Passed |
| `test_compute_queue_render_target_msaa` | Passed |
| `test_compute_queue_depth_stencil_msaa` | Passed |
| `test_copy_queue_buffer` | Passed |
| `test_copy_queue_buffer_image` | Passed |
| `test_copy_queue_render_target` | Passed |
| `test_copy_queue_depth_stencil` | Passed |
| `test_copy_queue_render_target_msaa` | Passed |
| `test_copy_queue_depth_stencil_msaa` | Passed |
| `test_sample_shading_coverage_mask` | Passed |
| `test_render_target_support_validation` | Passed |
| `test_descriptor_heap_broken_table_va` | Passed |
| `test_resource_retain_workaround` | Passed |
| `test_byte_buffer_addressing_wrap` | Passed |
| `test_structured_buffer_addressing_wrap` | Passed |
| `test_fp_truncate_roundtrips` | Passed |
| `test_raytracing_create_root_signature_from_subobject` | Passed |
| `test_misc_agility_sdk_feature_checks` | Failed |
| `test_query_heap_cpu_resolve_timestamp` | Failed |
| `test_query_heap_cpu_resolve_occlusion` | Failed |
| `test_buffer_descriptor_byte_offset` | Skip/TODO/empty |
| `test_raytracing_collection_handle_invariance` | Skip/TODO/empty |
| `test_copy_block_spam` | Skip/TODO/empty |
| `test_r16_texel_buffer_atomic` | Passed |
| `test_copy_texture_buffer_d24` | Passed |
| `test_sm69_fp16_isspecial` | Skip/TODO/empty |
| `test_sm69_long_vector_storage` | Skip/TODO/empty |
| `test_sm69_long_vector_intrinsics` | Skip/TODO/empty |
| `test_sm69_long_vector_waveops` | Skip/TODO/empty |
| `test_sm69_long_vector_load_store_heap_desc` | Skip/TODO/empty |
| `test_sm69_long_vector_load_store_root_desc` | Skip/TODO/empty |
| `test_shader_execution_reordering_basic` | Skip/TODO/empty |
| `test_shader_execution_reordering_trace` | Skip/TODO/empty |
| `test_shader_execution_reordering_ray_query` | Skip/TODO/empty |
| `test_descriptor_hoisting_root_descriptor` | Passed |
| `test_uninitialized_pixel_output_dxbc` | Passed |
| `test_uninitialized_pixel_output_dxil` | Passed |
| `test_conservative_ssbo_vectorization_dxbc_heap_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxbc_root_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxil_heap_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxil_root_desc` | Failed |
| `test_misaligned_root_desc_dxbc` | Passed |
| `test_misaligned_root_desc_dxil` | Passed |
