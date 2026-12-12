/// action_project_render_opaque_leaves(value)
/// @arg value

function action_project_render_opaque_leaves(value)
{
	if (!history_undo && !history_redo)
		history_set_var(action_project_render_opaque_leaves, project_render_opaque_leaves, value, true)
	
	project_render_opaque_leaves = value
	toast_new(e_toast.WARNING, text_get("alertreloadobjects"))
}

/// Stores the requested Smart Leaves state as an undoable project setting.
function action_project_render_smart_leaves(is_enabled)
{
	if (!history_undo && !history_redo)
	{
		history_set_var(action_project_render_smart_leaves, project_render_smart_leaves, is_enabled, true)
	}
	project_render_smart_leaves = is_enabled
	toast_new(e_toast.WARNING, text_get("alertreloadobjects"))
}
