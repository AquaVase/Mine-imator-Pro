/// Initialize shader-pack render settings.
function shaderpack_startup()
{
	globalvar project_shaderpack_path
	project_shaderpack_path = ""
}

/// CppSeparate BoolType shaderpack_set_archive(StringType)
/// Opens an OptiFine-compatible shader-pack archive.
function shaderpack_set_archive(path)
{
	project_shaderpack_path = path
	return false
}

/// CppSeparate BoolType shaderpack_is_loaded()
/// Returns whether the selected shader pack has a compiled final stage.
function shaderpack_is_loaded()
{
	return false
}

/// CppSeparate BoolType shaderpack_begin_scene(IntType, BoolType)
/// Selects inputs by target surface; returns whether a valid completed capture was retained.
function shaderpack_begin_scene(target_surface, keep_previous)
{
	return false
}

/// CppSeparate BoolType shaderpack_has_native_clouds()
/// Returns whether the active pack permits original block clouds; no inputs, boolean output.
function shaderpack_has_native_clouds()
{
	return true
}

/// CppSeparate BoolType shaderpack_capture_scene(RealType, RealType, VecType, MatrixType)
/// Captures scene depth and camera using native clip distances, position and TAA jitter; returns success.
function shaderpack_capture_scene(near_distance, far_distance, camera_position, jitter)
{
	return false
}

/// CppSeparate BoolType shaderpack_begin_geometry()
/// Retains native model draws for the selected scene until camera/depth capture completes.
function shaderpack_begin_geometry()
{
	return false
}

/// CppSeparate BoolType shaderpack_set_water(BoolType)
/// Tags subsequently captured native meshes as water or opaque; returns the selected tag.
function shaderpack_set_water(is_water)
{
	return is_water
}

/// CppSeparate void shaderpack_check_scenery_water(IntType, VecType)
/// Tests the camera position against the supplied water buffer at the current model transform.
function shaderpack_check_scenery_water(water_buffer, camera_position)
{
}

/// CppSeparate BoolType shaderpack_set_material_texture(IntType, StringType, BoolType, BoolType)
/// Retains a sprite/surface material image, its channel name and filtering for geometry capture; returns success.
function shaderpack_set_material_texture(texture_asset, channel, is_surface, has_filtering)
{
	return false
}

/// Captures sky time, timeline seconds, sun direction, sky/fog colors, and fog range for the selected target.
/// Uses the active render scene; takes no inputs and returns no value.
function shaderpack_update_environment()
{
	var fog_start = background_fog_distance - background_fog_size;
	var fog_end = background_fog_distance;
	if (!background_fog_show)
	{
		fog_start = cam_far
		fog_end = cam_far + 16
	}
	var has_water_ground = background_ground_name = "block/water_flow" || background_ground_name = "block/water_still";
	// The native background mesh is an infinite plane at z = -0.01.
	var is_eye_underwater = background_ground_show && has_water_ground && cam_from[Z] < -0.01;
	shaderpack_set_environment(background_sky_time, timeline_marker / project_tempo,
		background_sun_direction, background_sky_color_final, background_fog_color_final, fog_start, fog_end,
		is_eye_underwater, background_rain_strength, background_thunder_strength)
}

/// CppSeparate BoolType shaderpack_set_environment(RealType, RealType, VecType, IntType, IntType, RealType, RealType, BoolType, RealType, RealType)
/// Stores the supplied sky, fog, and camera water state; returns input validity.
function shaderpack_set_environment(sky_degrees, seconds, sun_direction, sky_color, fog_color, fog_start, fog_end, is_eye_underwater, rain_strength, thunder_strength)
{
	return false
}

/// CppSeparate BoolType shaderpack_apply(IntType)
/// Applies the shader pack final stage to the currently bound surface.
function shaderpack_apply(source_surface)
{
	return false
}
