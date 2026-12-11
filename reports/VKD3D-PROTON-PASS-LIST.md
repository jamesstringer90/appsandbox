# vkd3d-proton results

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

**590 cases.** 505 (85.59%) passed, 24 (4.07%) failed, 55 (9.32%) were skipped, marked TODO or empty, and 6 (1.02%) had unverified driver use.

The full run on QEMU rebuilt from published tag `2026-12-10` produced 504 passes, 24 failures, 56 skips/TODO/empty cases and 6 unverified cases. The shared fence rewind case initially skipped because the GPU had already signalled the fence; the independent second attempt passed all 650 assertions. The totals above include that second-attempt pass. No native queue retirement failures or persistent native memory exhaustion were recorded.

| Test | Result |
|---|---|
| `test_create_device` | Passed |
| `test_sdk_configuration_creation` | Driver use unverified |
| `test_sdk_configuration_set_sdk_path` | Driver use unverified |
| `test_sdk_configuration1` | Driver use unverified |
| `test_device_factory` | Passed |
| `test_device_factory_creation` | Driver use unverified |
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
| `test_fence_signal_order_deadlock_stress_plain` | Skipped, TODO or empty |
| `test_fence_signal_availability_plain` | Passed |
| `test_fence_pending_signal_cpu_rewind_shared` | Passed (second attempt; initial timing skip) |
| `test_fence_ping_pong_deadlock_stress_shared` | Passed |
| `test_fence_signal_order_deadlock_stress_shared` | Skipped, TODO or empty |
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
| `test_map_resource` | Passed |
| `test_map_placed_resources` | Passed |
| `test_bundle_state_inheritance` | Passed |
| `test_shader_instructions` | Failed |
| `test_shader_instructions_dxil` | Passed |
| `test_compute_shader_instructions` | Passed |
| `test_discard_instruction` | Passed |
| `test_shader_interstage_interface` | Passed |
| `test_shader_input_output_components` | Passed |
| `test_root_signature_byte_code` | Driver use unverified |
| `test_root_signature_byte_code2` | Driver use unverified |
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
| `test_get_resource_tiling` | Skipped, TODO or empty |
| `test_update_tile_mappings` | Skipped, TODO or empty |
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
| `test_vrs` | Skipped, TODO or empty |
| `test_vrs_dxil` | Skipped, TODO or empty |
| `test_vrs_image` | Skipped, TODO or empty |
| `test_vrs_depth_write_dxbc` | Skipped, TODO or empty |
| `test_vrs_depth_write_dxil` | Skipped, TODO or empty |
| `test_vrs_clip_distance` | Skipped, TODO or empty |
| `test_vrs_sample_mask` | Skipped, TODO or empty |
| `test_stress_suballocation` | Passed |
| `test_stress_suballocation_multithread` | Passed |
| `test_stress_suballocation_rebar` | Passed |
| `test_stress_fallback_render_target_allocation_device` | Passed |
| `test_placed_image_alignment` | Passed |
| `test_root_parameter_preservation` | Passed |
| `test_cbv_hoisting_sm51` | Passed |
| `test_cbv_hoisting_dxil` | Passed |
| `test_write_watch` | Passed |
| `test_conservative_rasterization_dxbc` | Skipped, TODO or empty |
| `test_conservative_rasterization_dxil` | Skipped, TODO or empty |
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
| `test_shader_sm66_wave_size` | Skipped, TODO or empty |
| `test_shader_sm66_quad_op_semantics` | Passed |
| `test_shader_sm66_compute_derivatives` | Passed |
| `test_shader_sm66_64bit_atomics` | Passed |
| `test_shader_sm66_is_helper_lane` | Passed |
| `test_get_copyable_footprints_planar` | Passed |
| `test_depth_stencil_test_no_dsv` | Passed |
| `test_depth_stencil_layout_tracking` | Passed |
| `test_copy_buffer_to_depth_stencil` | Passed |
| `test_map_texture_validation` | Passed |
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
| `test_root_descriptor_offset_sign` | Skipped, TODO or empty |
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
| `test_raytracing_opacity_micro_map` | Skipped, TODO or empty |
| `test_raytracing_opacity_micro_map_ray_query` | Skipped, TODO or empty |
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
| `test_uav_robustness_oob_structure_element_dxbc` | Skipped, TODO or empty |
| `test_uav_robustness_oob_structure_element_dxil` | Skipped, TODO or empty |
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
| `test_sampler_feedback_grad` | Skipped, TODO or empty |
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
| `test_sampler_rounding` | Skipped, TODO or empty |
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
| `test_sm68_wave_size_range` | Skipped, TODO or empty |
| `test_sm68_sample_cmp_bias_grad` | Passed |
| `test_planar_video_formats` | Passed |
| `test_vkd3d_dxvk_cmdbuf_interop` | Skipped, TODO or empty |
| `test_vkd3d_out_of_band_interop` | Passed |
| `test_large_texel_buffer_view` | Passed |
| `test_destruction_notifier_callback` | Passed |
| `test_destruction_notifier_interfaces` | Passed |
| `test_sparse_default_mapping` | Passed |
| `test_varying_nointerpolation_mixed_type_dxbc` | Passed |
| `test_varying_nointerpolation_mixed_type_dxil` | Passed |
| `test_divergent_buffer_index_varying` | Skipped, TODO or empty |
| `test_gs_topology_mismatch_dxbc` | Passed |
| `test_gs_topology_mismatch_dxil` | Passed |
| `test_sm67_helper_lane_only_wave_ops` | Passed |
| `test_srgb_unorm_mismatch_usage_aliasing` | Passed |
| `test_large_heap` | Passed |
| `test_wmma_matmul` | Skipped, TODO or empty |
| `test_wmma_fp8_fp32_conversions` | Skipped, TODO or empty |
| `test_wmma_fp32_fp8_conversions` | Skipped, TODO or empty |
| `test_wmma_fp32_fp8_special_conversions` | Skipped, TODO or empty |
| `test_wmma_matrix_length` | Skipped, TODO or empty |
| `test_wmma_extract_insert` | Skipped, TODO or empty |
| `test_wmma_lds_transpose` | Skipped, TODO or empty |
| `test_wmma_lds_layout` | Skipped, TODO or empty |
| `test_wmma_copy_transpose` | Skipped, TODO or empty |
| `test_wmma_alloca` | Skipped, TODO or empty |
| `test_wmma_multi_matmul` | Skipped, TODO or empty |
| `test_wmma_layout_assumptions` | Skipped, TODO or empty |
| `test_wmma_special_conversions` | Skipped, TODO or empty |
| `test_wmma_element_wise` | Skipped, TODO or empty |
| `test_ags_float8_conversion` | Skipped, TODO or empty |
| `test_tex2d_array_reinterpretation_sm51` | Passed |
| `test_tex2d_array_reinterpretation_dxil` | Passed |
| `test_tex1d_array_reinterpretation_sm51` | Passed |
| `test_tex1d_array_reinterpretation_dxil` | Passed |
| `test_rwtex2d_array_reinterpretation_sm51` | Passed |
| `test_rwtex2d_array_reinterpretation_dxil` | Passed |
| `test_rwtex1d_array_reinterpretation_sm51` | Passed |
| `test_rwtex1d_array_reinterpretation_dxil` | Passed |
| `test_heap_non_zeroed_behavior_stress` | Skipped, TODO or empty |
| `test_committed_non_zeroed_behavior_stress` | Skipped, TODO or empty |
| `test_vs_instance_input_nonuniform_workarounds` | Passed |
| `test_rgb9e5_rendering` | Passed |
| `test_derivative_hoisting_dxbc` | Passed |
| `test_derivative_hoisting_dxil` | Passed |
| `test_null_descriptor_resinfo_dxbc` | Passed |
| `test_null_descriptor_resinfo_dxil` | Passed |
| `test_root_signature_embedded` | Failed |
| `test_tight_resource_alignment` | Skipped, TODO or empty |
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
| `test_nvx_cubin` | Skipped, TODO or empty |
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
| `test_buffer_descriptor_byte_offset` | Skipped, TODO or empty |
| `test_raytracing_collection_handle_invariance` | Skipped, TODO or empty |
| `test_copy_block_spam` | Skipped, TODO or empty |
| `test_r16_texel_buffer_atomic` | Passed |
| `test_copy_texture_buffer_d24` | Passed |
| `test_sm69_fp16_isspecial` | Skipped, TODO or empty |
| `test_sm69_long_vector_storage` | Skipped, TODO or empty |
| `test_sm69_long_vector_intrinsics` | Skipped, TODO or empty |
| `test_sm69_long_vector_waveops` | Skipped, TODO or empty |
| `test_sm69_long_vector_load_store_heap_desc` | Skipped, TODO or empty |
| `test_sm69_long_vector_load_store_root_desc` | Skipped, TODO or empty |
| `test_shader_execution_reordering_basic` | Skipped, TODO or empty |
| `test_shader_execution_reordering_trace` | Skipped, TODO or empty |
| `test_shader_execution_reordering_ray_query` | Skipped, TODO or empty |
| `test_descriptor_hoisting_root_descriptor` | Passed |
| `test_uninitialized_pixel_output_dxbc` | Passed |
| `test_uninitialized_pixel_output_dxil` | Passed |
| `test_conservative_ssbo_vectorization_dxbc_heap_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxbc_root_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxil_heap_desc` | Failed |
| `test_conservative_ssbo_vectorization_dxil_root_desc` | Failed |
| `test_misaligned_root_desc_dxbc` | Passed |
| `test_misaligned_root_desc_dxil` | Passed |
