#pragma once
DECLARE_int32(anisotropic_override);
DECLARE_bool(async_shader_compilation);
DECLARE_bool(clear_memory_page_state);
DECLARE_bool(depth_float24_convert_in_pixel_shader);
DECLARE_bool(depth_float24_round);
DECLARE_bool(depth_transfer_not_equal_test);
DECLARE_path(dump_shaders);
DECLARE_bool(gamma_render_target_as_unorm16);
DECLARE_bool(gpu_3d_to_2d_texture);
DECLARE_bool(gpu_allow_invalid_fetch_constants);
DECLARE_bool(metal_allow_gamma_unorm16);
DECLARE_bool(metal_allow_tearing);
DECLARE_bool(metal_backend_telemetry);
DECLARE_int32(metal_backend_telemetry_interval);
DECLARE_bool(metal_cmdcost_all);
DECLARE_bool(metal_dedupe_gpu_access);
DECLARE_bool(metal_tile_resolve_half_bits);
DECLARE_bool(metal_fetch_constants_shared);
DECLARE_bool(metal_encode_thread);
DECLARE_bool(metal_encode_nosync);
DECLARE_bool(metal_xpass_defer_encoders);
DECLARE_bool(metal_direct_host_resolve);
DECLARE_bool(metal_float_constants_dirty_on_change);
DECLARE_bool(metal_force_bc_decompress);
DECLARE_int32(metal_heap_min_bytes);
DECLARE_bool(metal_pipeline_binary_archive);
DECLARE_int32(metal_pipeline_creation_threads);
DECLARE_bool(metal_presenter_debug_markers);
DECLARE_bool(metal_presenter_force_10bpc);
DECLARE_int32(metal_presenter_metalfx_color_processing);
DECLARE_int32(metal_presenter_metalfx_scale_x);
DECLARE_int32(metal_presenter_metalfx_scale_y);
DECLARE_bool(metal_presenter_use_backing_scale);
DECLARE_bool(metal_presenter_use_metalfx);
DECLARE_string(metal_residency_sets);
DECLARE_bool(metal_root_rebuild_detail_telemetry);
DECLARE_bool(metal_shader_disk_cache);
DECLARE_bool(metal_shared_memory_direct_write);
DECLARE_bool(metal_texture_cache_use_private);
DECLARE_bool(metal_texture_upload_via_blit);
DECLARE_bool(metal_transfer_fast_divmod);
DECLARE_bool(metal_transfer_in_draw_pass);
DECLARE_bool(metal_transfer_msaa_sample_id);
DECLARE_bool(metal_transfer_native_stencil_output);
DECLARE_bool(metal_use_heaps);
DECLARE_bool(occlusion_query_log);
DECLARE_bool(snorm16_render_target_full_range);
DECLARE_bool(submit_on_primary_buffer_end);

// User-facing Metal cvars (README.md, "Settings"; env REX_METAL_<NAME>).
DECLARE_bool(metal_native_first);
DECLARE_int32(metal_native_points);
DECLARE_bool(metal_native_shaders);
DECLARE_int32(metal_native_tess);
DECLARE_bool(metal_native_xlate);
DECLARE_string(metal_ns_cache_toolchain);
DECLARE_bool(metal_ns_specialize);
DECLARE_string(metal_msc_min_target);
DECLARE_bool(metal_occlusion_real);
DECLARE_int32(metal_present_drawables);
DECLARE_bool(metal_frame_gen);
DECLARE_string(metal_frame_gen_mode);
DECLARE_string(metal_upscale_mode);
DECLARE_double(metal_render_scale);
DECLARE_string(metal_res_scale);
DECLARE_bool(metal_resolve_to_texture);
DECLARE_int32(metal_resolve_readback_max_bytes);
DECLARE_bool(metal_resolve_read_watch);
DECLARE_bool(metal_retina);
DECLARE_string(metal_shader_prep);
DECLARE_double(metal_shader_prep_timeout_s);
DECLARE_string(metal_shader_seed);
DECLARE_string(metal_shader_prebuild);
DECLARE_string(metal_shader_prebuild_out);
DECLARE_int32(metal_pipeline_wait_budget_ms);
DECLARE_int32(metal_shader_seed_threads);
DECLARE_bool(metal_shader_seed_background);
DECLARE_bool(metal_shader_seed_precompile_blocking);
DECLARE_int32(metal_shader_seed_live_draws);
DECLARE_bool(metal_ssm_merge);
DECLARE_bool(metal_tile_resolve);
DECLARE_bool(metal_shadows_native);
DECLARE_bool(metal_texspace_native);
DECLARE_bool(metal_xfer_prewarm_defaults);
DECLARE_bool(metal_uniform_tessellation);
DECLARE_bool(metal_memexport_export_only);
DECLARE_bool(metal_vsync_phase_lock);
DECLARE_int32(metal_warmup_threads);

// Debug and diagnostic switch <name>: the environment variable
// REX_METAL_<name>; nullptr when unset.
// Not cached: call it once (static or setup), never per draw.
const char* MetalDebugEnv(const char* name);

// metal_upscale_mode; anything other than "metalfx" or "auto" is off.
enum class MetalUpscaleMode { kOff, kMetalFX, kAuto };
MetalUpscaleMode GetMetalUpscaleMode();
// metal_render_scale clamped to [0.5, 2.0] (1 for NaN).
float GetMetalRenderScale();

// Applies REX_* environment variables onto the Metal cvars at plugin creation.
void ApplyMetalEnv();

DECLARE_string(metal_shader_live_dump);
DECLARE_string(metal_shader_live_overrides);

DECLARE_string(metal_shader_constant_overrides);
DECLARE_string(metal_shader_constants);
