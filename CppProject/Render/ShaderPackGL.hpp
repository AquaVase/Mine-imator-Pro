#pragma once

#include <QOpenGLShaderProgram>
#include <QString>
#include <QVector>
#include <QHash>
#include <QVector4D>

namespace CppProject
{
	// One active uniform reflected from the linked driver program.
	struct ShaderPackUniform
	{
		QString name;
		QString typeName;
		int arraySize = 1;
	};

	// OpenGL source and reflection helpers shared by the pack renderer and GPU tests.
	struct ShaderPackGL
	{
		// Replaces a named value-option definition, preserving conditional branches and trailing comments.
		static void OverrideOptionValue(QString& source, const QString& name, const QString& value);
		// Guards Photon's homogeneous projection helper at zero W, returning finite offscreen NDC to reject history.
		static bool PrepareFiniteProjection(QString& source);
		// Prepares a compute stage with OptiFine macros and reflected dispatch constants while preserving shader logic.
		static QString PrepareComputeSource(QString source);
		// Storage and upload types for one supported color attachment format.
		struct ColorFormat
		{
			GLint internalFormat = GL_RGBA32F;
			GLenum pixelFormat = GL_RGBA;
			GLenum pixelType = GL_FLOAT;
			bool isInteger = false;
			bool isUnsigned = false;
		};

		struct ColorMetadata
		{
			QHash<int, ColorFormat> formats;
			QHash<int, bool> clearEnabled;
			QHash<int, QVector4D> clearColors;
			QHash<int, bool> mipmapEnabled;
		};

		// Reads active format, clear, clear-color, and per-stage mipmap constants using driver preprocessing.
		static bool ReadColorMetadata(const QString& source, ColorMetadata& metadata,
			QString& error, const QString& glslVersion = "330 core");

		// Regenerates a 2D input's mip chain and sets mip filtering, preserving the caller's texture binding.
		static bool GenerateColorMipmaps(GLuint textureId, bool isInteger, QString& error);

		// Resolves an OptiFine format token to its OpenGL storage and pixel transfer types.
		static bool FindColorFormat(const QString& name, ColorFormat& format);

		// Reads active format metadata (including OptiFine's block-comment constants) from a stage.
		static bool ReadColorFormats(const QString& source, QHash<int, ColorFormat>& formats,
			QString& error, const QString& glslVersion = "330 core");

		// Converts legacy sampling calls and reserved identifiers for core GLSL, preserving native UVs.
		static void PrepareLegacyCode(QString& source);

		// Adapts Minecraft geometry built-ins to native packed model attributes and per-draw transforms.
		static void PrepareGeometryVertex(QString& source);

		// Wraps albedo sampling within the captured atlas rectangle per fragment, preserving UV derivatives.
		static void PrepareGeometryFragment(QString& source);

		// Emulates fixed-function alpha testing after the fragment main, before any color/depth writes commit.
		static bool PrepareAlphaTest(QString& source, const QString& expression, QString& error);

		// Resolves native cloud visibility from properties and supported volumetric cloud option conventions.
		static bool ReadNativeCloudVisibility(const QHash<QString, QString>& properties, const QString& optionDefaults,
			bool& hasNativeClouds, QString& error, const QString& glslVersion = "330 core");

		// Reads active shadow resolution and projection distance without executing the shadow program.
		static bool ReadShadowSettings(const QString& source, int& resolution, float& distance,
			QString& error, const QString& glslVersion = "330 core", float* sunPathRotation = nullptr);
		// Reads an active noiseTextureResolution declaration, preserving the previous value when absent/inactive.
		static bool ReadNoiseResolution(const QString& source, int& resolution, QString& error,
			const QString& glslVersion = "330 core");

		// Returns OptiFine 1.20.1 platform/driver macros and default rendering-option multipliers.
		static QString CreateMacroHeader();

		// Returns at most four compiler-referenced source lines and their following lines.
		static QString DescribeCompileErrorSource(const QString& source, const QString& log);

		// Collects global option defaults from raw stages/includes without executing stage preprocessing.
		static QString BuildOptionDefaults(const QHash<QString, QByteArray>& sources);

		// Filters Java-style properties through their macro branches using global option defaults.
		static bool PreprocessProperties(const QByteArray& properties, const QString& optionDefaults,
			QByteArray& filtered, QString& error, const QString& glslVersion = "330 core", bool hasPhysicalDirectives = false);

		// Evaluates a properties expression using supplied option definitions (global defaults in production).
		// Preserves the caller program binding; false means evaluation failed, not that a pass is disabled.
		static bool EvaluateProgramCondition(const QString& expression, const QString& expandedSource,
			bool& isEnabled, QString& error, const QString& glslVersion = "330 core");

		// Returns active supported uniforms; rejects unsupported sampler types or excess units.
		static bool ReflectUniforms(QOpenGLShaderProgram& program,
			QVector<ShaderPackUniform>& uniforms, QString& error, bool hasImageBindings = false);
	};
}
