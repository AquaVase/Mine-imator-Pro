/// Apply the active shader-pack final stage from one surface to another.
function shaderpack_apply_surfaces(source_surface, destination_surface)
{
	if (!shaderpack_is_loaded() || source_surface = destination_surface)
	{
		return false
	}

	var is_applied = false
	surface_set_target(destination_surface)
	{
		draw_clear_alpha(c_black, 0)
		is_applied = shaderpack_apply(source_surface)
		if (!is_applied)
		{
			draw_surface_exists(source_surface, 0, 0)
		}
	}
	surface_reset_target()
	return is_applied
}
