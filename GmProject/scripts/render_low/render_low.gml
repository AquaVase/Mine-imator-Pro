/// render_low()
/// @desc Renders the scene in low quality.

function render_low()
{
	render_target = surface_require(render_target, render_width, render_height)
	shaderpack_begin_scene(render_target, false)
	var surf, finalsurf;
	render_surface[0] = surface_require(render_surface[0], render_width, render_height)
	surf = render_surface[0]
	
	render_alpha_hash = false
	render_alpha_hash_force = true
	
	surface_set_target(surf)
	{
		draw_clear_alpha(c_black, 0)
		
		// Background
		render_world_background()
		
		// World
		render_world_start()
		render_world_sky()
		shaderpack_begin_geometry()
		render_world(render_lights ? e_render_mode.COLOR_FOG_LIGHTS : e_render_mode.COLOR_FOG)
		render_world_done()
		if (shaderpack_is_loaded())
		{
			shaderpack_update_environment()
			shaderpack_capture_scene(cam_near, cam_far, cam_from, taa_matrix)
		}
		
		// Alpha fix
		render_set_projection_ortho(0, 0, render_width, render_height, 0)
		gpu_set_blendmode_ext(bm_src_color, bm_one)
		if (render_background)
			draw_box(0, 0, render_width, render_height, false, c_black, 1)
		else
		{
			render_world_start()
			render_world(e_render_mode.ALPHA_FIX)
			render_world_done()
		}
		gpu_set_blendmode(bm_normal)
	}
	surface_reset_target()
	
	if (render_effects_done)
		return 0
	
	finalsurf = render_post(surf)
	
	surface_set_target(render_target)
	{
		draw_clear_alpha(c_black, 0)
		draw_surface_exists(finalsurf, 0, 0)
	}
	surface_reset_target()
	var shaderpack_output_surf;
	shaderpack_output_surf = render_target
	if (!render_pass && shaderpack_is_loaded())
	{
		render_surface_shaderpack = surface_require(render_surface_shaderpack, render_width, render_height)
		shaderpack_output_surf = surface_create_ext2(render_width, render_height, false, false)
		surface_set_target(render_surface_shaderpack)
		{
			draw_clear_alpha(c_black, 0)
			draw_surface_exists(render_target, 0, 0)
		}
		surface_reset_target()
		shaderpack_apply_surfaces(render_surface_shaderpack, shaderpack_output_surf)
	}
	if (shaderpack_output_surf != render_target)
	{
		gpu_set_blendmode_ext(bm_one, bm_zero)
		surface_set_target(render_target)
		{
			draw_clear_alpha(c_black, 0)
			draw_surface_exists(shaderpack_output_surf, 0, 0)
		}
		surface_reset_target()
		gpu_set_blendmode(bm_normal)
		surface_free(shaderpack_output_surf)
	}
	
	render_alpha_hash_force = false
}
