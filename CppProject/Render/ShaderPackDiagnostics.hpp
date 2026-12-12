#pragma once

#include <QString>
#include <QStringList>

namespace CppProject
{
	// Creates an offscreen context and minimal application renderers for the diagnostic mode.
	// Takes no arguments; throws a QString when OpenGL setup fails.
	void InitializeShaderPackDiagnostics();

	// Loads requested packs, renders a fixed scene, and writes JSON/images to explicit output paths.
	// Returns a process exit code; startupError is reported without creating a window.
	int RunShaderPackDiagnostics(const QStringList& arguments, const QString& startupError);
}
