/// action_project_shaderpack()
/// Selects and loads an OptiFine-compatible shader-pack archive.
function action_project_shaderpack()
{
	var shaderpack_path = file_dialog_open_pack()
	if (shaderpack_path = "")
		return 0

	project_shaderpack_path = ""
	if (shaderpack_set_archive(shaderpack_path))
		project_shaderpack_path = shaderpack_path
}
