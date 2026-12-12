#include "Render/ShaderPack.hpp"
#include "Render/ShaderPackRouting.hpp"
#include "Render/ShaderPackGL.hpp"
#include "Render/ShaderPackScene.hpp"
#include "Render/ShaderPackProperties.hpp"
#include "Render/ShaderPackTexture.hpp"
#include "Render/ShaderPackUniforms.hpp"

#define ZIP_STATIC
#include <zip.h>

#include <QCoreApplication>
#include <QMap>
#include <QTemporaryDir>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QBuffer>
#include <QColor>
#include <QImage>

#include <iostream>
#include <memory>
#include <array>
#include <cmath>
#include <cstring>

// Verifies pack-local CTM declarations and tile selection against the OptiFine reference layouts.
bool RunConnectedTextureRulesTests();

namespace
{
	// Validates image/raw texture uploads using the shared archive fixture and current GL context.
	bool RunTextureGpuTests(QOpenGLFunctions_3_3_Core& functions);

	// Checks expression dependencies, scalar/vector syntax, lazy branches, errors, and isolated smoother histories.
	bool RunCustomUniformTests()
	{
		CppProject::ShaderPackProperties properties;
		CppProject::ShaderPackUniforms uniforms;
		QString error;
		QByteArray declarations = "uniform.vec2.screenSize=vec2(viewWidth, viewHeight)\n"
			"variable.float.pixelStep=1.0 / viewWidth\n"
			"uniform.vec2.texelSize=vec2(pixelStep, 1.0 / viewHeight)\n"
			"uniform.float.math=1 + 2 * 3 - 4 / 2 + pow(2, 3) + frac(-0.25)\n"
			"uniform.float.modulo=(-5 % 3) + fmod(-5, 3)\n"
			"uniform.float.component=screenSize.y + gbufferProjection.2.3 + cameraPosition.x\n"
			"uniform.float.lazy=if(false, 1 / 0, true, 7, UNAVAILABLE)\n"
			"uniform.bool.shortOr=true || UNAVAILABLE\n"
			"uniform.bool.shortAnd=false && UNAVAILABLE\n"
			"uniform.bool.compare=equals(0.5, 0.5001, 0.001) && in(3, 1, 2, 3)\n"
			"uniform.int.integerValue=3.9\n"
			"uniform.float.missing=unavailableEnvironment\n"
			"uniform.float.cycle=cycleVariable\nvariable.float.cycleVariable=cycle\n"
			"uniform.float.nonfinite=1 / 0\n"
			"uniform.int.overflow=1e30\n"
			"uniform.vec3.wrongComponents=vec2(1, 2)\n"
			"uniform.float.unknown=unsupportedFunction(1)\n";
		if (!properties.Parse(declarations, error) || !uniforms.Load(properties, error))
		{
			std::cerr << "Custom uniform parsing failed: " << error.toStdString() << '\n';
			return false;
		}
		CppProject::ShaderPackUniforms::Values inputs;
		inputs.insert("viewWidth", {"float", {128.0}});
		inputs.insert("viewHeight", {"float", {96.0}});
		inputs.insert("gbufferProjection.2.3", {"float", {-1.0}});
		inputs.insert("cameraPosition", {"vec3", {2.0, 3.0, 4.0}});
		CppProject::ShaderPackUniforms::SmoothHistory history;
		QStringList unavailable;
		CppProject::ShaderPackUniforms::Values results = uniforms.Evaluate(inputs, history, 0.1, unavailable);
		if (unavailable.size() != 6 || results.size() != 10 ||
			results.value("screenSize").components != QVector<double>({128.0, 96.0}) ||
			results.value("texelSize").components != QVector<double>({1.0 / 128.0, 1.0 / 96.0}) ||
			results.value("math").components != QVector<double>({13.75}) ||
			results.value("modulo").components != QVector<double>({-1.0}) ||
			results.value("component").components != QVector<double>({97.0}) ||
			results.value("lazy").components != QVector<double>({7.0}) ||
			results.value("compare").components != QVector<double>({1.0}) ||
			results.value("shortOr").components != QVector<double>({1.0}) ||
			results.value("shortAnd").components != QVector<double>({0.0}) ||
			results.value("integerValue").components != QVector<double>({3.0}))
		{
			std::cerr << "Custom uniform evaluation lost math, dependencies, errors, or lazy branches.\n";
			return false;
		}
		declarations = "uniform.float.smoothed=smooth(3, current, 1.0, 2.0)\n"
			"uniform.float.shared=smoothed + smoothed\n"
			"uniform.float.autoSmoothed=smooth(current, 1.0, 2.0)\n"
			"uniform.float.failed=smooth(9, current, 1.0, 1.0) + UNAVAILABLE\n";
		if (!properties.Parse(declarations, error) || !uniforms.Load(properties, error))
		{
			return false;
		}
		inputs.insert("current", {"float", {0.0}});
		uniforms.Evaluate(inputs, history, 0.1, unavailable);
		inputs.insert("current", {"float", {1.0}});
		results = uniforms.Evaluate(inputs, history, 0.1, unavailable);
		double expectedSmooth = 0.1 * (4.61 - 1.0 / 1.13);
		double smoothed = results.value("smoothed").components.value(0, -1.0);
		double shared = results.value("shared").components.value(0, -1.0);
		if (std::abs(smoothed - expectedSmooth) > 0.000001 || std::abs(shared - 2.0 * smoothed) > 0.000001 || history.contains("id:9"))
		{
			std::cerr << "Smoother history advanced more than once or retained a failed expression.\n";
			return false;
		}
		CppProject::ShaderPackUniforms::SmoothHistory otherTargetHistory;
		CppProject::ShaderPackUniforms::Values otherResults = uniforms.Evaluate(inputs, otherTargetHistory, 0.1, unavailable);
		if (otherResults.value("smoothed").components != QVector<double>({1.0}))
		{
			std::cerr << "Smoother state leaked between preview/export targets.\n";
			return false;
		}
		const QList<QByteArray> invalidDeclarations = {
			"uniform.float.invalid=1 + )\n",
			"uniform.float.invalid=vec2(1,)\n",
			"uniform.float.invalid=1; runScript()\n",
			"uniform.float.duplicate=1\nvariable.float.duplicate=2\n"
		};
		for (const QByteArray& declaration : invalidDeclarations)
		{
			if (!properties.Parse(declaration, error) || uniforms.Load(properties, error) || error.isEmpty())
			{
				std::cerr << "Malformed or duplicate custom uniform expression was accepted.\n";
				return false;
			}
		}
		return true;
	}

	// Checks Java-style property parsing, duplicate keys, empty expressions, and dimension isolation.
	bool RunPropertiesTests()
	{
		CppProject::ShaderPackProperties properties;
		QString error;
		QByteArray source = "# A comment ending with a slash does not continue: \\\n"
			"program.composite2.enabled=false\n"
			"program.world0/composite2.enabled : \\u0044OF && \\\n    !TAAU\n"
			"program.world-1/composite2.enabled=true\n"
			"program.world0/composite21.enabled FXAA\n"
			"program.world0/composite21.enabled = BLOOM\n"
			"program.world0/composite3.enabled=\n"
			"program.world0/composite\\:test.enabled=true\n"
			"! ignored property\n"
			"flip.composite1.colortex0=false\nflip.composite1.colortex3=true\n"
			"texture.composite.colortex3= textures/lut.bin TEXTURE_2D RGB16 3 1 RGB UNSIGNED_SHORT\n";
		if (!properties.Parse(source, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		QString expression;
		if (!properties.FindProgramCondition("composite2", "world0", expression) || expression != "DOF && !TAAU" ||
			!properties.FindProgramCondition("composite21", "world0", expression) || expression != "BLOOM" ||
			!properties.FindProgramCondition("composite2", "", expression) || expression != "false" ||
			properties.FindProgramCondition("composite2", "world1", expression))
		{
			std::cerr << "Program properties lost their expressions, override order, or dimension isolation.\n";
			return false;
		}
		if (!properties.FindProgramCondition("composite3", "world0", expression) || !expression.isEmpty() ||
			!properties.FindProgramCondition("composite:test", "world0", expression) || expression != "true")
		{
			std::cerr << "Empty conditions or escaped property separators were parsed incorrectly.\n";
			return false;
		}
		QHash<int, bool> flips;
		if (!properties.GetBufferFlips("composite1", flips, error) || flips.size() != 2 || flips.value(0) || !flips.value(3) ||
			properties.GetProperties("texture.composite.").size() != 1 ||
			CppProject::ShaderPackRouting::SelectFlips({0, 1, -1}, flips) != QVector<int>({1, 3}))
		{
			std::cerr << "Texture properties or explicit/unwritten attachment flips were lost.\n";
			return false;
		}
		CppProject::ShaderPackAttachmentState state;
		state.CommitWrites({0, 1, 3});
		QVector<int> selectedFlips = CppProject::ShaderPackRouting::SelectFlips({0, 1}, flips);
		state.CommitWrites(selectedFlips);
		if (state.GetReadBank(0) != 0 || state.GetReadBank(1) != 1 || state.GetReadBank(3) != 1)
		{
			std::cerr << "Explicit flip=false changed the input bank or an unwritten flip was ignored.\n";
			return false;
		}
		if (properties.Parse("program.final.enabled=\\u12xz\n", error) || error.isEmpty() ||
			properties.FindProgramCondition("composite2", "world0", expression))
		{
			std::cerr << "Malformed program properties retained stale conditions.\n";
			return false;
		}
		if (!properties.Parse("flip.composite.colortex3=maybe\n", error) || properties.GetBufferFlips("composite", flips, error))
		{
			std::cerr << "An invalid flip boolean was silently accepted.\n";
			return false;
		}
		QHash<int, CppProject::ShaderPackProperties::BufferSize> sizes;
		QByteArray sizeSource = "size.buffer.colortex4=192 108\nsize.buffer.gaux3=0.5 0.5\n"
			"size.buffer.colortex9=1.0 1.0\nsize.buffer.colortex10=1 1\n";
		if (!properties.Parse(sizeSource, error) || !properties.GetBufferSizes(sizes, error) || sizes.size() != 4 ||
			sizes.value(4).Resolve(QSize(1281, 721)) != QSize(192, 108) ||
			sizes.value(6).Resolve(QSize(1281, 721)) != QSize(640, 360) ||
			sizes.value(9).Resolve(QSize(1281, 721)) != QSize(1281, 721) ||
			sizes.value(10).Resolve(QSize(1281, 721)) != QSize(1, 1))
		{
			std::cerr << "Fixed/relative buffer sizes, aliases, or truncation were parsed incorrectly.\n";
			return false;
		}
		const QList<QByteArray> invalidSizes = {
			"size.buffer.colortex16=10 10\n", "size.buffer.texture=10 10\n",
			"size.buffer.colortex3=0 10\n", "size.buffer.colortex3=-1 10\n",
			"size.buffer.colortex3=nan 1.0\n", "size.buffer.colortex3=0.5\n"
		};
		for (const QByteArray& invalidSize : invalidSizes)
		{
			if (!properties.Parse(invalidSize, error) || properties.GetBufferSizes(sizes, error) || !sizes.isEmpty())
			{
				std::cerr << "An invalid buffer size was accepted or retained previous dimensions.\n";
				return false;
			}
		}
		CppProject::ShaderPackProperties::BufferSize overflowingSize;
		overflowingSize.width = std::numeric_limits<float>::max();
		if (overflowingSize.Resolve(QSize(1280, 720)).isValid())
		{
			std::cerr << "A relative buffer size overflowed without being rejected.\n";
			return false;
		}
		QString optionSource = "// #define SHADOW_BIAS 0\n#define SHADOW_BIAS 0 //[0 1]\n"
			"#if ALTERNATE\n  # define SHADOW_BIAS 0\n#endif\n#define SHADOW_BIAS_OTHER 0\n";
		CppProject::ShaderPackGL::OverrideOptionValue(optionSource, "SHADOW_BIAS", "1");
		QString expectedOptions = "// #define SHADOW_BIAS 0\n#define SHADOW_BIAS 1 //[0 1]\n"
			"#if ALTERNATE\n  # define SHADOW_BIAS 1\n#endif\n#define SHADOW_BIAS_OTHER 0\n";
		if (optionSource != expectedOptions)
		{
			std::cerr << "A shader option override altered comments, conditions, or another option name.\n";
			return false;
		}
		return true;
	}

	// Executes guarded homogeneous projection on the GPU; singular points reject history while valid points retain their coordinates.
	bool RunFiniteProjectionGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QString helper = "vec4 project(mat4 projectionMatrix, vec3 point)\n{\n"
			"    return projectionMatrix * vec4(point, 1.0);\n}\n"
			"vec3 project_and_divide(mat4 projectionMatrix, vec3 point)\n{\n"
			"    vec4 projectedPosition = project(projectionMatrix, point);\n"
			"    return projectedPosition.xyz / projectedPosition.w;\n}\n";
		if (!CppProject::ShaderPackGL::PrepareFiniteProjection(helper) || CppProject::ShaderPackGL::PrepareFiniteProjection(helper))
		{
			std::cerr << "The finite projection guard was missed or applied more than once.\n";
			return false;
		}
		QString vertex = "#version 330 core\n"
			"// Generates one covering triangle from its vertex index.\nvoid main()\n{\n"
			"    vec2 positions[3] = vec2[3](vec2(-1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
			"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
		QString fragment = "#version 330 core\nout vec4 color;\n" + helper +
			"// Checks finite offscreen rejection and unchanged perspective division for an ordinary point.\n"
			"void main()\n{\n    mat4 projectionMatrix = mat4(1.0);\n"
			"    projectionMatrix[3][3] = 0.0;\n    projectionMatrix[2][3] = -1.0;\n"
			"    vec3 rejected = project_and_divide(projectionMatrix, vec3(0.0));\n"
			"    vec3 ordinary = project_and_divide(projectionMatrix, vec3(1.0, 2.0, -4.0));\n"
			"    bool isValid = !any(isnan(rejected)) && !any(isinf(rejected));\n"
			"    isValid = isValid && all(greaterThan(abs(rejected.xy), vec2(1.0)));\n"
			"    isValid = isValid && distance(ordinary, vec3(0.25, 0.5, -1.0)) < 0.000001;\n"
			"    color = vec4(float(isValid));\n}\n";
		GLint previousFramebuffer = 0;
		GLint previousProgram = 0;
		GLint previousVertexArray = 0;
		GLint previousViewport[4] = {};
		functions.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
		functions.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVertexArray);
		functions.glGetIntegerv(GL_VIEWPORT, previousViewport);
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program.link())
		{
			std::cerr << "Finite projection probe: " << program.log().toStdString() << '\n';
			return false;
		}
		QOpenGLFramebufferObject framebuffer(1, 1);
		framebuffer.bind();
		program.bind();
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		functions.glViewport(0, 0, 1, 1);
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		uchar pixel[4] = {};
		functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
		functions.glBindFramebuffer(GL_FRAMEBUFFER, previousFramebuffer);
		functions.glUseProgram(previousProgram);
		functions.glBindVertexArray(previousVertexArray);
		functions.glViewport(previousViewport[0], previousViewport[1], previousViewport[2], previousViewport[3]);
		functions.glDeleteVertexArrays(1, &vertexArray);
		if (pixel[0] != 255 || pixel[3] != 255)
		{
			std::cerr << "Homogeneous projection produced an invalid history coordinate or changed ordinary projection.\n";
			return false;
		}
		return functions.glGetError() == GL_NO_ERROR;
	}

	// Checks commented/conditional metadata, integer sampling/reflection, and exact 32-bit preservation.
	bool RunFormatGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QString error;
		int noiseResolution = 256;
		QString noiseSource = "#define NOISE_QUALITY 2\n#if NOISE_QUALITY == 2\n"
			"const int noiseTextureResolution = 128;\n#else\nconst int noiseTextureResolution = 0;\n#endif\n";
		if (!CppProject::ShaderPackGL::ReadNoiseResolution(noiseSource, noiseResolution, error) || noiseResolution != 128 ||
			!CppProject::ShaderPackGL::ReadNoiseResolution("#if 0\nconst int noiseTextureResolution = 0;\n#endif\n", noiseResolution, error) ||
			noiseResolution != 128 || CppProject::ShaderPackGL::ReadNoiseResolution("const int noiseTextureResolution = 0;\n", noiseResolution, error))
		{
			std::cerr << "Noise metadata ignored active/inactive branches or accepted an invalid dimension.\n";
			return false;
		}
		int shadowResolution = 0;
		float shadowDistance = 0.0f;
		float sunPathRotation = 0.0f;
		QString shadowSource = "#define SHADOW_QUALITY 1\n#if SHADOW_QUALITY == 1\n"
			"const int shadowMapResolution = 512;\nconst float shadowDistance = 96.0;\nconst float sunPathRotation = -40.0;\n"
			"#else\nconst int shadowMapResolution = 0;\nconst float shadowDistance = -1.0;\n#endif\n";
		if (!CppProject::ShaderPackGL::ReadShadowSettings(shadowSource, shadowResolution, shadowDistance, error, "330 core", &sunPathRotation) ||
			shadowResolution != 512 || shadowDistance != 96.0f || sunPathRotation != -40.0f)
		{
			std::cerr << "Shadow settings ignored an active branch: " << error.toStdString() << '\n';
			return false;
		}
		if (!CppProject::ShaderPackGL::ReadShadowSettings("", shadowResolution, shadowDistance, error) ||
			shadowResolution != 1024 || shadowDistance != 160.0f ||
			CppProject::ShaderPackGL::ReadShadowSettings("const int shadowMapResolution = 0;\n", shadowResolution, shadowDistance, error))
		{
			std::cerr << "Shadow settings lost their defaults or accepted an invalid map size.\n";
			return false;
		}
		QHash<int, CppProject::ShaderPackGL::ColorFormat> formats;
		QString source = "#define QUALITY 2\n/*\nconst int colortex3Format = RGBA32UI;\n*/\n"
			"#if QUALITY == 2\nconst int colortex1Format = RGBA16_SNORM;\n"
			"#else\nconst int colortex1Format = UNKNOWN_DISABLED_FORMAT;\n#endif\n"
			"const int colortex18Format = RGBA16;\nconst int gaux2Format = RGBA16F;\n";
		GLint callerProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &callerProgram);
		if (!CppProject::ShaderPackGL::ReadColorFormats(source, formats, error) || formats.size() != 3 ||
			formats.value(3).internalFormat != GL_RGBA32UI || !formats.value(3).isUnsigned ||
			formats.value(1).internalFormat != GL_RGBA16_SNORM || formats.value(5).internalFormat != GL_RGBA16F)
		{
			std::cerr << "Conditional/commented attachment formats were read incorrectly: " << error.toStdString() << '\n';
			return false;
		}
		source += "/*\nconst bool gaux1Clear = false;\n"
			"const vec4 colortex0ClearColor = vec4(0.25, 0.5, 0.75, 1.0);\n*/\n"
			"#if QUALITY == 2\nconst bool colortex0MipmapEnabled = true;\n"
			"#else\nconst bool colortex0MipmapEnabled = false;\n#endif\n"
			"const bool gaux2MipmapEnabled = true;\nconst bool gaux2MipmapEnabled = false;\n"
			"#if 0\nconst bool colortex5Format = true;\n#endif\n";
		CppProject::ShaderPackGL::ColorMetadata metadata;
		if (!CppProject::ShaderPackGL::ReadColorMetadata(source, metadata, error) ||
			!metadata.mipmapEnabled.value(0) || metadata.mipmapEnabled.value(5, true) ||
			metadata.clearEnabled.value(4, true) || metadata.clearColors.value(0) != QVector4D(0.25f, 0.5f, 0.75f, 1.0f))
		{
			std::cerr << "Conditional/legacy clear and mipmap metadata was lost: " << error.toStdString() << '\n';
			return false;
		}
		GLint restoredProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &restoredProgram);
		if (restoredProgram != callerProgram)
		{
			std::cerr << "Format metadata probing changed the caller shader.\n";
			return false;
		}
		QString vertexSource = "#version 330 core\n"
			"// Draws a covering triangle without vertex buffers.\n"
			"void main()\n{\n"
			"    vec2 position = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
			"    gl_Position = vec4(position * 2.0 - 1.0, 0.0, 1.0);\n}\n";
		QString fragmentSource = "#version 330 core\nuniform usampler2D unsignedInput;\n"
			"uniform isampler2D signedInput;\nout vec4 color;\n"
			"// Compares packed integer bits before converting the boolean result to a display color.\n"
			"void main()\n{\n"
			"    uvec4 unsignedValue = texelFetch(unsignedInput, ivec2(0), 0);\n"
			"    ivec4 signedValue = texelFetch(signedInput, ivec2(0), 0);\n"
			"    bool unsignedMatches = all(equal(unsignedValue, uvec4(0xffffffffu, 0x80000001u, 16777217u, 7u)));\n"
			"    bool signedMatches = all(equal(signedValue, ivec4(-2147483647, 2147483647, -16777217, 11)));\n"
			"    color = vec4(float(unsignedMatches), float(signedMatches), 0.0, 1.0);\n}\n";
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource) || !program.link())
		{
			std::cerr << program.log().toStdString() << '\n';
			return false;
		}
		QVector<CppProject::ShaderPackUniform> uniforms;
		if (!CppProject::ShaderPackGL::ReflectUniforms(program, uniforms, error) || uniforms.size() != 2)
		{
			std::cerr << "Integer sampler reflection failed: " << error.toStdString() << '\n';
			return false;
		}
		for (const CppProject::ShaderPackUniform& uniform : uniforms)
		{
			QString expectedType = uniform.name == "unsignedInput" ? "usampler2D" : "isampler2D";
			if (uniform.typeName != expectedType)
			{
				return false;
			}
		}
		QOpenGLFramebufferObject framebuffer(1, 1);
		framebuffer.bind();
		program.bind();
		GLuint textures[2] = {};
		functions.glGenTextures(2, textures);
		const GLuint unsignedPixels[4] = {0xffffffffu, 0x80000001u, 16777217u, 7u};
		const GLint signedPixels[4] = {-2147483647, 2147483647, -16777217, 11};
		for (int textureIndex = 0; textureIndex < 2; textureIndex++)
		{
			CppProject::ShaderPackGL::ColorFormat format;
			QString formatName = textureIndex == 0 ? "RGBA32UI" : "RGBA32I";
			CppProject::ShaderPackGL::FindColorFormat(formatName, format);
			functions.glActiveTexture(GL_TEXTURE0 + textureIndex);
			functions.glBindTexture(GL_TEXTURE_2D, textures[textureIndex]);
			const void* pixels = textureIndex == 0 ? static_cast<const void*>(unsignedPixels) : static_cast<const void*>(signedPixels);
			functions.glTexImage2D(GL_TEXTURE_2D, 0, format.internalFormat, 1, 1, 0, format.pixelFormat, format.pixelType, pixels);
			functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		}
		program.setUniformValue("unsignedInput", 0);
		program.setUniformValue("signedInput", 1);
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		functions.glViewport(0, 0, 1, 1);
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		uchar pixel[4] = {};
		functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
		functions.glDeleteVertexArrays(1, &vertexArray);
		functions.glDeleteTextures(2, textures);
		functions.glActiveTexture(GL_TEXTURE0);
		functions.glUseProgram(callerProgram);
		return pixel[0] == 255 && pixel[1] == 255 && pixel[2] == 0 && functions.glGetError() == GL_NO_ERROR;
	}

	// Checks mip reduction, regeneration after writes, filtering, and caller texture-unit/binding preservation.
	bool RunMipmapGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		GLint previousActiveTexture = 0;
		functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActiveTexture);
		functions.glActiveTexture(GL_TEXTURE5);
		GLint previousTexture = 0;
		functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		GLuint texture = 0;
		functions.glGenTextures(1, &texture);
		functions.glBindTexture(GL_TEXTURE_2D, texture);
		std::array<float, 64> pixels = {};
		for (int pixelIndex = 0; pixelIndex < 16; pixelIndex++)
		{
			int row = pixelIndex / 4;
			int column = pixelIndex % 4;
			pixels[pixelIndex * 4] = column < 2 ? 0.0f : 1.0f;
			pixels[pixelIndex * 4 + 1] = row < 2 ? 0.0f : 1.0f;
			pixels[pixelIndex * 4 + 2] = 0.5f;
			pixels[pixelIndex * 4 + 3] = 1.0f;
		}
		functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 4, 4, 0, GL_RGBA, GL_FLOAT, pixels.data());
		functions.glBindTexture(GL_TEXTURE_2D, previousTexture);
		QString error;
		if (!CppProject::ShaderPackGL::GenerateColorMipmaps(texture, false, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		GLint restoredTexture = 0;
		GLint restoredActiveTexture = 0;
		functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &restoredTexture);
		functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &restoredActiveTexture);
		if (restoredTexture != previousTexture || restoredActiveTexture != GL_TEXTURE5)
		{
			std::cerr << "Mipmap generation changed the caller texture unit/binding.\n";
			return false;
		}
		functions.glBindTexture(GL_TEXTURE_2D, texture);
		float reduced[4] = {};
		functions.glGetTexImage(GL_TEXTURE_2D, 2, GL_RGBA, GL_FLOAT, reduced);
		GLint minFilter = 0;
		functions.glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minFilter);
		if (minFilter != GL_LINEAR_MIPMAP_LINEAR || std::abs(reduced[0] - 0.5f) > 0.00001f ||
			std::abs(reduced[1] - 0.5f) > 0.00001f || std::abs(reduced[2] - 0.5f) > 0.00001f)
		{
			std::cerr << "Mipmap reduction or filtering is incorrect.\n";
			return false;
		}
		for (int pixelIndex = 0; pixelIndex < 16; pixelIndex++)
		{
			pixels[pixelIndex * 4] = 0.0f;
			pixels[pixelIndex * 4 + 1] = 1.0f;
			pixels[pixelIndex * 4 + 2] = 0.0f;
		}
		functions.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_FLOAT, pixels.data());
		if (!CppProject::ShaderPackGL::GenerateColorMipmaps(texture, false, error))
		{
			return false;
		}
		functions.glGetTexImage(GL_TEXTURE_2D, 2, GL_RGBA, GL_FLOAT, reduced);
		functions.glBindTexture(GL_TEXTURE_2D, previousTexture);
		functions.glDeleteTextures(1, &texture);
		functions.glActiveTexture(previousActiveTexture);
		return reduced[0] == 0.0f && reduced[1] == 1.0f && reduced[2] == 0.0f && functions.glGetError() == GL_NO_ERROR;
	}

	// Checks repeated atlas sampling across negative and multiple positive tile intervals for all albedo paths.
	bool RunGeometrySamplingGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		GLint callerProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &callerProgram);
		QString fragment = "uniform sampler2D gtexture;\nuniform sampler2D normals;\nuniform sampler2D specular;\n"
			"uniform int samplingMode;\nuniform int materialChannel;\n"
			"layout(location=0) out vec4 outputColor;\n"
			"// Uses continuous UVs spanning four repeats of a small tile inside a larger atlas.\n"
			"void main()\n{\n"
			"    vec2 coordinate = vec2(0.25 + (gl_FragCoord.x / 2.0 - 1.0) * 0.5, 0.5);\n"
			"    if (materialChannel == 1)\n    {\n"
			"        if (samplingMode == 0)\n        {\n            outputColor = texture(normals, coordinate);\n        }\n"
			"        else if (samplingMode == 1)\n        {\n            outputColor = textureLod(normals, coordinate, 0.0);\n        }\n"
			"        else\n        {\n            outputColor = textureGrad(normals, coordinate, dFdx(coordinate), dFdy(coordinate));\n        }\n"
			"        return;\n    }\n"
			"    if (materialChannel == 2)\n    {\n"
			"        if (samplingMode == 0)\n        {\n            outputColor = texture(specular, coordinate);\n        }\n"
			"        else if (samplingMode == 1)\n        {\n            outputColor = textureLod(specular, coordinate, 0.0);\n        }\n"
			"        else\n        {\n            outputColor = textureGrad(specular, coordinate, dFdx(coordinate), dFdy(coordinate));\n        }\n"
			"        return;\n    }\n"
			"    if (samplingMode == 0)\n    {\n        outputColor = texture(gtexture, coordinate);\n    }\n"
			"    else if (samplingMode == 1)\n    {\n        outputColor = textureLod(gtexture, coordinate, 0.0);\n    }\n"
			"    else\n    {\n        outputColor = textureGrad(gtexture, coordinate, dFdx(coordinate), dFdy(coordinate));\n    }\n}\n";
		CppProject::ShaderPackGL::PrepareGeometryFragment(fragment);
		QString vertex = "#version 330 core\n// Produces one covering triangle for the sampling probe.\n"
			"void main()\n{\n    vec2 positions[3] = vec2[3](vec2(-1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
			"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, "#version 330 core\n" + fragment) || !program.link())
		{
			std::cerr << program.log().toStdString() << '\n';
			return false;
		}
		uchar atlasPixels[128] = {};
		for (int pixelIndex = 0; pixelIndex < 32; pixelIndex++)
		{
			int column = pixelIndex % 8;
			int row = pixelIndex / 8;
			bool isInsideTile = column >= 2 && column < 6 && row >= 1 && row < 3;
			atlasPixels[pixelIndex * 4] = isInsideTile && column >= 4 ? 0 : 255;
			atlasPixels[pixelIndex * 4 + 1] = isInsideTile && column >= 4 ? 255 : 0;
			atlasPixels[pixelIndex * 4 + 2] = isInsideTile ? 0 : 255;
			atlasPixels[pixelIndex * 4 + 3] = 255;
		}
		GLuint texture = 0;
		functions.glGenTextures(1, &texture);
		functions.glActiveTexture(GL_TEXTURE0);
		functions.glBindTexture(GL_TEXTURE_2D, texture);
		functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlasPixels);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		QOpenGLFramebufferObject framebuffer(8, 1);
		framebuffer.bind();
		functions.glBindTexture(GL_TEXTURE_2D, texture);
		functions.glViewport(0, 0, 8, 1);
		functions.glDisable(GL_DEPTH_TEST);
		functions.glDisable(GL_BLEND);
		functions.glDisable(GL_CULL_FACE);
		program.bind();
		program.setUniformValue("gtexture", 0);
		program.setUniformValue("normals", 0);
		program.setUniformValue("specular", 0);
		program.setUniformValue("miPackUvRect", QVector4D(0.25f, 0.25f, 0.5f, 0.5f));
		// These channels deliberately occupy different atlas regions from the albedo.
		program.setUniformValue("miPackNormalUvRect", QVector4D(0.0f, 0.0f, 0.25f, 0.25f));
		program.setUniformValue("miPackSpecularUvRect", QVector4D(0.75f, 0.75f, 0.25f, 0.25f));
		program.setUniformValue("miPackRepeat", true);
		for (int probeIndex = 0; probeIndex < 9; probeIndex++)
		{
			int samplingMode = probeIndex % 3;
			int materialChannel = probeIndex / 3;
			program.setUniformValue("materialChannel", materialChannel);
			program.setUniformValue("samplingMode", samplingMode);
			functions.glDrawArrays(GL_TRIANGLES, 0, 3);
			uchar pixels[32] = {};
			functions.glReadPixels(0, 0, 8, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
			for (int pixelIndex = 0; pixelIndex < 8; pixelIndex++)
			{
				uchar expectedRed = materialChannel > 0 || pixelIndex % 2 == 0 ? 255 : 0;
				uchar expectedGreen = materialChannel == 0 && pixelIndex % 2 == 1 ? 255 : 0;
				uchar expectedBlue = materialChannel > 0 ? 255 : 0;
				if (pixels[pixelIndex * 4] != expectedRed || pixels[pixelIndex * 4 + 1] != expectedGreen ||
					pixels[pixelIndex * 4 + 2] != expectedBlue)
				{
					std::cerr << "Atlas sampling clamped, crossed tile bounds, or wrapped before interpolation.\n";
					return false;
				}
			}
		}
		functions.glDeleteTextures(1, &texture);
		functions.glDeleteVertexArrays(1, &vertexArray);
		functions.glUseProgram(callerProgram);
		return functions.glGetError() == GL_NO_ERROR;
	}

	// Verifies pack alpha comparisons discard all MRT writes and depth, including boundary alpha values.
	bool RunAlphaTestGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		struct AlphaCase
		{
			QString setting;
			bool hasLeftPixel;
			bool hasRightPixel;
			bool hasRgbOutput = false;
		};
		const QVector<AlphaCase> cases = {{"GREATER 0.1", false, true}, {"GEQUAL 0.1", true, true},
			{"LESS 0.1", false, false}, {"LEQUAL 0.1", true, false}, {"EQUAL 0.1", true, false},
			{"NOTEQUAL 0.1", false, true}, {"NEVER 0", false, false}, {"ALWAYS 0", true, true},
			{"off", true, true}, {"GREATER 0.1", true, true, true}};
		GLint callerProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &callerProgram);
		QOpenGLFramebufferObjectFormat format;
		format.setAttachment(QOpenGLFramebufferObject::Depth);
		QOpenGLFramebufferObject framebuffer(QSize(2, 1), format);
		framebuffer.addColorAttachment(QSize(2, 1));
		framebuffer.bind();
		const GLenum drawBuffers[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
		functions.glDrawBuffers(2, drawBuffers);
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		functions.glViewport(0, 0, 2, 1);
		functions.glEnable(GL_DEPTH_TEST);
		functions.glDepthMask(GL_TRUE);
		functions.glDepthFunc(GL_LESS);
		functions.glDisable(GL_BLEND);
		functions.glDisable(GL_CULL_FACE);
		QString error;
		for (const AlphaCase& testCase : cases)
		{
			CppProject::ShaderPackProperties properties;
			QString expression;
			float alphaReference = -1.0f;
			QByteArray property = ("alphaTest.gbuffers_terrain=" + testCase.setting).toUtf8();
			if (!properties.Parse(property, error) || !properties.GetAlphaTest("gbuffers_terrain", expression, error) ||
				!properties.GetAlphaTestReference("gbuffers_terrain", alphaReference, error))
			{
				return false;
			}
			float expectedAlphaReference = testCase.setting.startsWith("GREATER ") ? 0.1f : 0.0f;
			if (std::abs(alphaReference - expectedAlphaReference) > 0.00001f)
			{
				std::cerr << "alphaTestRef did not match OptiFine's alpha state for " << testCase.setting.toStdString() << '\n';
				return false;
			}
			QString fragment = "// Writes two buffers with distinct alpha to check fragment-wide rejection.\n"
				"void main()\n{\n    float alpha = gl_FragCoord.x < 1.0 ? 0.1 : 0.8;\n"
				"    gl_FragData[0] = vec4(1.0, 0.0, 0.0, alpha);\n"
				"    gl_FragData[1] = vec4(0.0, 0.0, 1.0, 1.0);\n}\n";
			if (testCase.hasRgbOutput)
			{
				fragment = "#if 0\nlayout(location=0) out vec4 firstOutput;\n"
					"#else\nlayout(location=0) out vec3 firstOutput;\n#endif\n"
					"layout(location=1) out vec4 secondOutput;\n"
					"// RGB output implicitly supplies alpha one even when an inactive branch declares RGBA.\n"
					"void main()\n{\n    firstOutput = vec3(1.0, 0.0, 0.0);\n"
					"    secondOutput = vec4(0.0, 0.0, 1.0, 1.0);\n}\n";
			}
			if (!CppProject::ShaderPackGL::PrepareAlphaTest(fragment, expression, error))
			{
				return false;
			}
			fragment.replace("gl_FragData[0]", "firstOutput");
			fragment.replace("gl_FragData[1]", "secondOutput");
			if (!testCase.hasRgbOutput)
			{
				fragment = "layout(location=0) out vec4 firstOutput;\nlayout(location=1) out vec4 secondOutput;\n" + fragment;
			}
			fragment = "#version 330 core\n" + fragment;
			QString vertex = "#version 330 core\n// Generates a covering triangle without vertex buffers.\n"
				"void main()\n{\n    vec2 positions[3] = vec2[3](vec2(-1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
				"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
			QOpenGLShaderProgram program;
			if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
				!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program.link())
			{
				std::cerr << program.log().toStdString() << '\n';
				return false;
			}
			program.bind();
			functions.glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
			functions.glClearDepth(0.8);
			functions.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			functions.glDrawArrays(GL_TRIANGLES, 0, 3);
			float depths[2] = {};
			functions.glReadPixels(0, 0, 2, 1, GL_DEPTH_COMPONENT, GL_FLOAT, depths);
			for (int attachmentIndex = 0; attachmentIndex < 2; attachmentIndex++)
			{
				uchar pixels[8] = {};
				functions.glReadBuffer(GL_COLOR_ATTACHMENT0 + attachmentIndex);
				functions.glReadPixels(0, 0, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
				for (int pixelIndex = 0; pixelIndex < 2; pixelIndex++)
				{
					bool hasPixel = pixelIndex == 0 ? testCase.hasLeftPixel : testCase.hasRightPixel;
					bool hasExpectedColor = hasPixel ? pixels[pixelIndex * 4 + 1] == 0 : pixels[pixelIndex * 4 + 1] == 255;
					float expectedDepth = hasPixel ? 0.5f : 0.8f;
					if (!hasExpectedColor || std::abs(depths[pixelIndex] - expectedDepth) > 0.00001f)
					{
						std::cerr << "Alpha test changed MRT/depth rejection for " << testCase.setting.toStdString() << '\n';
						return false;
					}
				}
			}
		}
		functions.glDeleteVertexArrays(1, &vertexArray);
		functions.glUseProgram(callerProgram);
		functions.glDisable(GL_DEPTH_TEST);
		functions.glClearDepth(1.0);
		return functions.glGetError() == GL_NO_ERROR;
	}

	// Checks geometry coordinate/normal/UV/color/lightmap adaptation by rasterizing native-space vertices.
	bool RunGeometryAdapterGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QString adapted = "attribute vec4 mc_Entity;\nattribute vec2 mc_midTexCoord;\nattribute vec4 at_tangent;\n"
			"out vec4 result;\n"
			"// Exposes actual transformed native attributes as a pass/fail pixel.\n"
			"void main()\n{\n"
			"    vec3 normal = gl_Normal;\n    vec4 tint = gl_Color;\n"
			"    vec2 uv = gl_MultiTexCoord0.st;\n"
			"    vec2 light = (gl_TextureMatrix[1] * gl_MultiTexCoord1).st;\n"
			"    bool isValid = distance(normal, vec3(0.0, 0.0, 1.0)) < 0.00001;\n"
			"    isValid = isValid && distance(tint, vec4(0.5, 0.125, 0.75, 0.5)) < 0.00001;\n"
			"    isValid = isValid && distance(uv, vec2(0.2, 0.425)) < 0.00001;\n"
			"    isValid = isValid && distance(mc_midTexCoord, uv) < 0.00001;\n"
			"    isValid = isValid && distance(light, vec2(0.5, 0.96875)) < 0.00001;\n"
			"    isValid = isValid && mc_Entity.x == 7.0 && at_tangent.x > 0.999;\n"
			"    result = vec4(float(isValid));\n    gl_Position = ftransform();\n}\n";
		CppProject::ShaderPackGL::PrepareGeometryVertex(adapted);
		adapted.replace("attribute", "in");
		QString vertexSource = "#version 330 core\nin vec3 in_Normal;\nin vec4 in_Colour;\n"
			"in vec3 in_Tangent;\nin vec4 in_Wave;\nuniform mat4 _uMatrixMVP;\n" + adapted;
		QString fragmentSource = "#version 330 core\nin vec4 result;\nout vec4 color;\n"
			"// Retains the geometry adapter's attribute checks through fragment output.\n"
			"void main()\n{\n    color = result;\n}\n";
		GLint callerProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &callerProgram);
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource))
		{
			std::cerr << "Geometry adapter probe: " << program.log().toStdString() << '\n';
			return false;
		}
		const char* feedbackName = "gl_Position";
		functions.glTransformFeedbackVaryings(program.programId(), 1, &feedbackName, GL_INTERLEAVED_ATTRIBS);
		if (!program.link())
		{
			std::cerr << program.log().toStdString() << '\n';
			return false;
		}
		QOpenGLFramebufferObject framebuffer(1, 1);
		framebuffer.bind();
		program.bind();
		QMatrix4x4 model;
		model.fill(0.0f);
		model(0, 0) = 1.0f / 16.0f;
		model(1, 2) = 1.0f / 16.0f;
		model(2, 1) = -1.0f / 16.0f;
		model(3, 3) = 1.0f;
		QMatrix4x4 normal = model.inverted().transposed();
		program.setUniformValue("miPackModelMatrix", model);
		program.setUniformValue("miPackNormalMatrix", normal);
		program.setUniformValue("_uMatrixMVP", QMatrix4x4());
		program.setUniformValue("miPackTint", QVector4D(1.0f, 0.5f, 1.0f, 0.5f));
		program.setUniformValue("miPackUvRect", QVector4D(0.1f, 0.2f, 0.4f, 0.5f));
		program.setUniformValue("miPackEntity", QVector4D(7.0f, 0.0f, 0.0f, 0.0f));
		GLuint vertexArray = 0;
		GLuint vertexBuffer = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		functions.glGenBuffers(1, &vertexBuffer);
		functions.glBindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
		// Native X/Z coordinates become a covering triangle after Z-up axis conversion and block scaling.
		const float positions[] = {-16.0f, 0.0f, -16.0f, 48.0f, 0.0f, -16.0f, -16.0f, 0.0f, 48.0f};
		functions.glBufferData(GL_ARRAY_BUFFER, sizeof(positions), positions, GL_STATIC_DRAW);
		int position = program.attributeLocation("in_Position");
		functions.glEnableVertexAttribArray(position);
		functions.glVertexAttribPointer(position, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
		program.setAttributeValue("in_Normal", QVector3D(0.0f, -1.0f, 0.0f));
		program.setAttributeValue("in_Colour", QVector4D(0.5f, 0.25f, 0.75f, 1.0f));
		program.setAttributeValue("in_Tangent", QVector3D(1.0f, 0.0f, 0.0f));
		program.setAttributeValue("in_Wave", QVector4D(0.0f, 0.0f, 0.5f, 0.0f));
		program.setAttributeValue("in_TextureCoord", QVector2D(0.25f, 0.75f));
		functions.glViewport(0, 0, 1, 1);
		functions.glDisable(GL_CULL_FACE);
		functions.glDisable(GL_DEPTH_TEST);
		functions.glDisable(GL_BLEND);
		functions.glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		functions.glClear(GL_COLOR_BUFFER_BIT);
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		uchar result[4] = {};
		functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, result);
		program.setAttributeValue("in_Normal", QVector3D());
		program.setAttributeValue("in_Tangent", QVector3D());
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		uchar missingAttributesResult[4] = {};
		functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, missingAttributesResult);
		GLuint feedbackBuffer = 0;
		functions.glGenBuffers(1, &feedbackBuffer);
		functions.glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, feedbackBuffer);
		functions.glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(float) * 4, nullptr, GL_STREAM_READ);
		functions.glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedbackBuffer);
		functions.glEnable(GL_RASTERIZER_DISCARD);
		// Reads the final projected native vertex from the GPU without relying on changes to a one-pixel silhouette.
		auto readPosition = [&functions]()
		{
			functions.glBeginTransformFeedback(GL_POINTS);
			functions.glDrawArrays(GL_POINTS, 0, 1);
			functions.glEndTransformFeedback();
			float position[4] = {};
			functions.glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(position), position);
			return QVector4D(position[0], position[1], position[2], position[3]);
		};
		QVector4D stationaryPosition = readPosition();
		program.setAttributeValue("in_Wave", QVector4D(1.0f, 1.0f, 0.5f, 0.0f));
		program.setUniformValue("miPackWindMotion", QVector4D(0.0f, 2.0f, 8.0f, 1.0f));
		QVector4D firstWindPosition = readPosition();
		QVector4D repeatedWindPosition = readPosition();
		program.setUniformValue("miPackWindMotion", QVector4D(60.0f, 2.0f, 8.0f, 1.0f));
		QVector4D laterWindPosition = readPosition();
		program.setUniformValue("miPackWindMotion", QVector4D(60.0f, 2.0f, 8.0f, 0.0f));
		QVector4D disabledWindPosition = readPosition();
		program.setAttributeValue("in_Wave", QVector4D());
		program.setUniformValue("miPackWindMotion", QVector4D(60.0f, 2.0f, 8.0f, 1.0f));
		QVector4D rigidPosition = readPosition();
		bool hasChangingWind = (firstWindPosition - stationaryPosition).length() > 0.0001f &&
			(laterWindPosition - firstWindPosition).length() > 0.0001f;
		bool hasStableWindControls = firstWindPosition == repeatedWindPosition &&
			disabledWindPosition == stationaryPosition && rigidPosition == stationaryPosition;
		functions.glDisable(GL_RASTERIZER_DISCARD);
		functions.glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
		functions.glDeleteBuffers(1, &feedbackBuffer);
		functions.glDeleteBuffers(1, &vertexBuffer);
		functions.glDeleteVertexArrays(1, &vertexArray);
		functions.glUseProgram(callerProgram);
		bool hasValidAttributes = result[0] == 255 && result[1] == 255 && result[2] == 255 && result[3] == 255;
		bool hasSafeMissingAttributes = missingAttributesResult[0] == 255 && missingAttributesResult[3] == 255;
		return hasValidAttributes && hasSafeMissingAttributes && hasChangingWind && hasStableWindControls && functions.glGetError() == GL_NO_ERROR;
	}

	// Checks that properties use shader option branches without compiling disabled program bodies.
	bool RunConditionGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		struct ConditionCase
		{
			QString source;
			QString expression;
			bool expected;
		};
		const QVector<ConditionCase> cases = {
			{"//#define DOF\n#ifndef DOF\n#error This pass is disabled\n#endif\ninvalid shader body\n", "DOF", false},
			{"#define BLOOM\n//#define DOF\n#define QUALITY 2\n", "BLOOM && !DOF && QUALITY >= 2", true},
			{"#define BLOOM\n#undef BLOOM\n", "BLOOM", false},
			{"/*\n#define DOF\n*/\n//#define DOF\n", "DOF", false},
			{"#if 1\n#define BLOOM\n#else\n#define DOF\n#endif\n", "BLOOM && !DOF", true},
			{"const float QUALITY = 1.5;\nconst bool USE_BLOOM = true;\n", "USE_BLOOM && QUALITY > 1.0", true},
			{"#if __VERSION__ >= 330\n#define BLOOM\n#endif\n", "BLOOM", true},
			{"#define QUALITY \\\n 3\n", "QUALITY == 3", true},
			{"#if 0\nconst float QUALITY = 100.0;\n#else\nconst float QUALITY = 0.5;\n#endif\n", "QUALITY > 0.6", false},
			{"#error disabled literal\n", "false", false},
			{"", "VOXY", false},
			{"", "!VOXY && !DISTANT_HORIZONS && !IS_IRIS", true},
			{"", "MC_NORMAL_MAP && MC_SPECULAR_MAP", true},
			{"", "true", true}
		};
		struct CloudCase
		{
			QString options;
			QString property;
			bool hasNativeClouds;
		};
		const QVector<CloudCase> cloudCases = {{"#define CLOUDS 2\n#define CLOUD_BASE -1\n", "", false},
			{"#define CLOUDS 3\n#define CLOUD_BASE -1\n", "", true},
			{"#define CLOUDS 0\n#define CLOUD_BASE -1\n", "", false},
			{"#define VOLUMETRIC_CLOUDS\n", "", false}, {"", "off", false}, {"", "fancy", true}, {"", "", true}};
		for (const CloudCase& testCase : cloudCases)
		{
			bool hasNativeClouds = true;
			QString error;
			if (!CppProject::ShaderPackGL::ReadNativeCloudVisibility({{"clouds", testCase.property}}, testCase.options,
				hasNativeClouds, error) || hasNativeClouds != testCase.hasNativeClouds)
			{
				std::cerr << "Native cloud visibility failed: " << error.toStdString() << '\n';
				return false;
			}
		}
		QByteArray blockProperties;
		for (int blockIndex = 0; blockIndex < 1300; blockIndex++)
		{
			blockProperties += "block." + QByteArray::number(blockIndex + 1000) + "=minecraft:stone\n";
		}
		blockProperties += "block.20000=minecraft:water \\\n#if MC_VERSION >= 11300\n minecraft:flowing_water \\\n"
			"#else\n invalid:block \\\n#endif\n minecraft:bubble_column\n";
		QByteArray filteredBlocks;
		QString blockError;
		CppProject::ShaderPackProperties parsedBlocks;
		if (!CppProject::ShaderPackGL::PreprocessProperties(blockProperties, "", filteredBlocks, blockError, "330 core", true) ||
			!parsedBlocks.Parse(filteredBlocks, blockError))
		{
			std::cerr << "Physical block-property preprocessing failed: " << blockError.toStdString() << '\n';
			return false;
		}
		QHash<QString, QString> blockMappings = parsedBlocks.GetProperties("block.");
		QString waterMapping = blockMappings.value("block.20000");
		if (blockMappings.size() != 1301 || !waterMapping.contains("minecraft:flowing_water") ||
			!waterMapping.contains("minecraft:bubble_column") || waterMapping.contains("invalid:block"))
		{
			std::cerr << "Large block mappings exceeded a probe limit or joined inactive physical branches.\n";
			return false;
		}
		GLint callerProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &callerProgram);
		for (const ConditionCase& testCase : cases)
		{
			bool isEnabled = false;
			QString error;
			if (!CppProject::ShaderPackGL::EvaluateProgramCondition(testCase.expression, testCase.source, isEnabled, error) ||
				isEnabled != testCase.expected)
			{
				std::cerr << "Program condition selected the wrong pass: " << testCase.expression.toStdString()
					<< ' ' << error.toStdString() << '\n';
				return false;
			}
			GLint restoredProgram = 0;
			functions.glGetIntegerv(GL_CURRENT_PROGRAM, &restoredProgram);
			if (restoredProgram != callerProgram)
			{
				std::cerr << "Program condition evaluation changed the caller's program binding.\n";
				return false;
			}
		}
		// The disabled Photon TAAU body has an unmatched #endif; option discovery must ignore it.
		QHash<QString, QByteArray> optionSources;
		optionSources.insert("settings.glsl", "//#define TAAU\n#define BLOOM\n#define FXAA_DEFINE 1 //[-1 1]\n");
		optionSources.insert("program/disabled.fsh", "#endif\n#error disabled body\n");
		optionSources.insert("other/vertex.vsh", "const bool EXTRA_OPTION = true;\n");
		QString optionDefaults = CppProject::ShaderPackGL::BuildOptionDefaults(optionSources);
		bool hasEnabledGlobalCondition = false;
		QString globalError;
		if (!CppProject::ShaderPackGL::EvaluateProgramCondition("!TAAU && BLOOM && EXTRA_OPTION", optionDefaults,
			hasEnabledGlobalCondition, globalError) || !hasEnabledGlobalCondition)
		{
			std::cerr << "Global option discovery compiled a disabled body or missed another stage: "
				<< globalError.toStdString() << '\n';
			return false;
		}
		QByteArray propertySource = "program.world0/composite2.enabled=BLOOM\n"
			"#if FXAA_DEFINE == -1\nprogram.world0/composite7.enabled=UNDECLARED_FXAA\n"
			"program.world0/final.enabled=\\\n false\n"
			"program.world0/escaped.enabled=false\\\\\n"
			"#else\nprogram.world0/final.enabled=true\n#endif\n"
			"#ifdef MC_OS_WINDOWS\nprogram.world0/platform.enabled=true\n#endif\n"
			"# comment ending in a slash \\\nprogram.world0/comment.enabled=true\n";
		QByteArray filteredProperties;
		CppProject::ShaderPackProperties properties;
		QString expression;
		if (!CppProject::ShaderPackGL::PreprocessProperties(propertySource, optionDefaults,
			filteredProperties, globalError) || !properties.Parse(filteredProperties, globalError) ||
			properties.FindProgramCondition("composite7", "world0", expression) ||
			properties.FindProgramCondition("escaped", "world0", expression) ||
			!properties.FindProgramCondition("final", "world0", expression) || expression != "true" ||
			!properties.FindProgramCondition("comment", "world0", expression) || expression != "true")
		{
			std::cerr << "Property macro branches, continuations, or duplicate precedence failed: "
				<< globalError.toStdString() << '\n';
			return false;
		}
		GLint restoredGlobalProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &restoredGlobalProgram);
		if (restoredGlobalProgram != callerProgram)
		{
			std::cerr << "Global option/property evaluation changed the live caller shader.\n";
			return false;
		}
		bool isEnabled = false;
		QString error;
		if (CppProject::ShaderPackGL::EvaluateProgramCondition("", "", isEnabled, error) || error.isEmpty())
		{
			std::cerr << "An empty program condition did not fail explicitly.\n";
			return false;
		}
		// Suppress the expected compiler warning; the returned error remains part of the assertion.
		QtMessageHandler previousHandler = qInstallMessageHandler(
			[](QtMsgType, const QMessageLogContext&, const QString&) {});
		bool isEvaluated = CppProject::ShaderPackGL::EvaluateProgramCondition("UNKNOWN_OPTION", "", isEnabled, error);
		qInstallMessageHandler(previousHandler);
		if (isEvaluated || error.isEmpty())
		{
			std::cerr << "Unknown program options were silently treated as disabled.\n";
			return false;
		}
		return functions.glGetError() == GL_NO_ERROR;
	}

	// Validates world-axis/unit conversion and projection-depth reconstruction at native near/far distances.
	bool RunCameraTests()
	{
		QVector3D nativePosition(24.0f, -48.0f, 80.0f);
		QVector3D forward = QVector3D(0.2f, 1.0f, 0.1f).normalized();
		QVector3D side = QVector3D::crossProduct(QVector3D(0.0f, 0.0f, 1.0f), forward).normalized();
		QVector3D up = QVector3D::crossProduct(forward, side);
		QMatrix4x4 nativeView;
		nativeView.setRow(0, QVector4D(side, -QVector3D::dotProduct(side, nativePosition)));
		nativeView.setRow(1, QVector4D(up, -QVector3D::dotProduct(up, nativePosition)));
		nativeView.setRow(2, QVector4D(forward, -QVector3D::dotProduct(forward, nativePosition)));
		float nativeNear = 0.8f;
		float nativeFar = 16000.0f;
		QMatrix4x4 nativeProjection;
		nativeProjection.fill(0.0f);
		nativeProjection(0, 0) = 1.25f;
		nativeProjection(1, 1) = -2.0f;
		nativeProjection(2, 2) = nativeFar / (nativeFar - nativeNear);
		nativeProjection(2, 3) = -nativeNear * nativeFar / (nativeFar - nativeNear);
		nativeProjection(3, 2) = 1.0f;
		CppProject::ShaderPackCamera camera;
		QString error;
		if (!camera.SetFromNative(nativeView, nativeProjection, nativePosition,
			nativeNear, nativeFar, 16.0f, true, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		if ((camera.position - QVector3D(1.5f, 5.0f, 3.0f)).length() > 0.0001f ||
			std::abs(camera.nearDistance - 0.05f) > 0.0001f || std::abs(camera.farDistance - 1000.0f) > 0.0001f)
		{
			std::cerr << "Minecraft camera world axes or block units were converted incorrectly.\n";
			return false;
		}
		const QVector<float> testedDistances = {nativeNear, 16.0f, 320.0f, nativeFar};
		QMatrix4x4 nativeInverseView = nativeView.inverted();
		QMatrix4x4 packInverseProjection = camera.projection.inverted();
		for (float nativeDistance : testedDistances)
		{
			QVector4D nativeViewPoint(0.1f * nativeDistance, -0.15f * nativeDistance, nativeDistance, 1.0f);
			QVector4D nativeWorldPoint = nativeInverseView * nativeViewPoint;
			QVector3D blockWorldPoint(nativeWorldPoint.x(), nativeWorldPoint.z(), -nativeWorldPoint.y());
			blockWorldPoint /= 16.0f;
			QVector3D relativeBlockPoint = blockWorldPoint - camera.position;
			QVector4D packViewPoint = camera.modelView * QVector4D(relativeBlockPoint, 1.0f);
			QVector4D packClipPoint = camera.projection * packViewPoint;
			QVector4D nativeClipPoint = nativeProjection * nativeViewPoint;
			QVector3D expectedClip(nativeClipPoint.x(), nativeClipPoint.y(),
				2.0f * nativeClipPoint.z() - nativeClipPoint.w());
			expectedClip /= nativeClipPoint.w();
			QVector3D actualClip = packClipPoint.toVector3DAffine();
			if ((expectedClip - actualClip).length() > 0.0005f)
			{
				std::cerr << "Camera conversion changed projected scene coordinates.\n";
				return false;
			}
			QVector4D reconstructedPoint = packInverseProjection * QVector4D(actualClip, 1.0f);
			QVector3D reconstructedView = reconstructedPoint.toVector3DAffine();
			float relativeError = (reconstructedView - packViewPoint.toVector3D()).length();
			relativeError /= std::max(1.0f, packViewPoint.toVector3D().length());
			// Float depth loses precision at the far plane; verify a relative reconstruction bound.
			if (relativeError > 0.005f)
			{
				std::cerr << "Converted depth and projection cannot reconstruct the scene position.\n";
				return false;
			}
		}
		if (camera.SetFromNative(nativeView, nativeProjection, nativePosition, 0.0f, nativeFar, 16.0f, true, error))
		{
			std::cerr << "Invalid camera clip distances were accepted.\n";
			return false;
		}
		QMatrix4x4 jitter;
		jitter(0, 3) = 0.002f;
		jitter(1, 3) = -0.003f;
		QMatrix4x4 jitteredProjection = jitter * nativeProjection;
		CppProject::ShaderPackCamera importedCamera;
		if (!importedCamera.SetFromNative(nativeView, jitteredProjection, nativePosition,
			nativeNear, nativeFar, 1.0f, false, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		QVector3D relativeNativePoint = forward * 64.0f;
		QVector4D importedViewPoint = importedCamera.modelView * QVector4D(relativeNativePoint, 1.0f);
		QVector4D importedClipPoint = importedCamera.projection * importedViewPoint;
		QVector4D nativeWorldPoint(nativePosition + relativeNativePoint, 1.0f);
		QVector4D nativeCameraPoint = nativeView * nativeWorldPoint;
		QVector4D jitteredNativeClip = jitteredProjection * nativeCameraPoint;
		QVector3D expectedJitteredClip(jitteredNativeClip.x(), jitteredNativeClip.y(),
			2.0f * jitteredNativeClip.z() - jitteredNativeClip.w());
		expectedJitteredClip /= jitteredNativeClip.w();
		QVector3D actualImportedClip = importedClipPoint.toVector3DAffine();
		if ((expectedJitteredClip - actualImportedClip).length() > 0.0001f || importedCamera.position != nativePosition)
		{
			std::cerr << "Y-up import cameras lost their coordinates or TAA projection offset.\n";
			return false;
		}
		return true;
	}

	// Checks environment axes, camera-space celestial vectors, timeline time, and target isolation.
	bool RunEnvironmentTests()
	{
		CppProject::ShaderPackEnvironment environment;
		QVector3D sky(0.2f, 0.4f, 0.7f);
		QVector3D fog(0.5f, 0.6f, 0.8f);
		if (!environment.SetFromNative(-90.0, 3.5, QVector3D(0.0f, -1.0f, 1.0f), sky, fog, 160.0f, 320.0f, 16.0f) ||
			environment.sunAngle != 0.0f || environment.animationSeconds != 3.5 || environment.skyColor != sky ||
			environment.fogColor != fog || environment.fogStart != 10.0f || environment.fogEnd != 20.0f)
		{
			std::cerr << "Environment capture lost sky phase, timeline seconds, colors, or native fog units.\n";
			return false;
		}
		QVector3D expectedSun = QVector3D(0.0f, 1.0f, 1.0f).normalized();
		CppProject::ShaderPackCamera camera;
		camera.modelView.rotate(40.0f, 0.0f, 1.0f, 0.0f);
		QVector3D viewSun = environment.GetSunPosition(camera);
		QVector3D reconstructedSun = camera.modelView.inverted().mapVector(viewSun) / 100.0f;
		QVector3D reconstructedUp = camera.modelView.inverted().mapVector(environment.GetUpPosition(camera)) / 100.0f;
		if ((reconstructedSun - expectedSun).length() > 0.00001f || (reconstructedUp - QVector3D(0.0f, 1.0f, 0.0f)).length() > 0.00001f)
		{
			std::cerr << "Celestial positions used world axes instead of camera-space OptiFine coordinates.\n";
			return false;
		}
		CppProject::ShaderPackSceneCache cache;
		cache.Select(101, false).environment = environment;
		CppProject::ShaderPackEnvironment exportEnvironment;
		if (!exportEnvironment.SetFromNative(90.0, 9.0, QVector3D(1.0f, 0.0f, -1.0f), sky, fog, 0.0f, 16.0f, 16.0f))
		{
			return false;
		}
		cache.Select(202, false).environment = exportEnvironment;
		if (cache.Select(101, true).environment.animationSeconds != 3.5 ||
			cache.Select(202, true).environment.sunAngle != 0.5f)
		{
			std::cerr << "Export environment overwrote preview sky/time inputs.\n";
			return false;
		}
		if (environment.SetFromNative(0.0, 0.0, QVector3D(), sky, fog, 0.0f, 16.0f, 16.0f) ||
			environment.SetFromNative(0.0, std::numeric_limits<double>::infinity(), expectedSun, sky, fog, 0.0f, 16.0f, 16.0f) ||
			environment.animationSeconds != 3.5)
		{
			std::cerr << "Invalid environment capture replaced the preceding valid frame inputs.\n";
			return false;
		}
		for (int phaseIndex = 0; phaseIndex < 64; phaseIndex++)
		{
			environment.sunAngle = static_cast<float>(phaseIndex) / 64.0f;
			double rawPhase = std::fmod(environment.GetWorldTime() / 24000.0 + 0.75, 1.0);
			const double pi = 3.14159265358979323846;
			double easedPhase = (2.0 * rawPhase + 0.5 - 0.5 * std::cos(rawPhase * pi)) / 3.0;
			double geometricPhase = std::fmod(easedPhase + 0.25, 1.0);
			double phaseDifference = std::abs(geometricPhase - environment.sunAngle);
			phaseDifference = std::min(phaseDifference, 1.0 - phaseDifference);
			if (phaseDifference > 0.000001)
			{
				std::cerr << "Pack worldTime reconstructed a celestial phase different from the shadow camera.\n";
				return false;
			}
			QVector3D canonicalSun = environment.GetCelestialDirection(-40.0f);
			double expectedHeight = std::sin(environment.sunAngle * 2.0 * pi) * std::cos(40.0 * pi / 180.0);
			if (std::abs(canonicalSun.length() - 1.0f) > 0.000001f || std::abs(canonicalSun.y() - expectedHeight) > 0.000001)
			{
				std::cerr << "Declared sun-path rotation disagrees with the pack's celestial direction.\n";
				return false;
			}
		}
		return true;
	}

	// Verifies interleaved preview/export inputs, completed-sample reuse, and release invalidation.
	bool RunSceneCacheTests()
	{
		CppProject::ShaderPackSceneCache cache;
		CppProject::ShaderPackSceneInput& preview = cache.Select(101, false);
		preview.camera.position = QVector3D(1.0f, 2.0f, 3.0f);
		preview.isValid = true;
		if (preview.GetPreviousCamera().position != preview.camera.position || preview.GetFrameTime(1000) <= 0.0f)
		{
			std::cerr << "The first shader frame has an invalid previous camera or zero time step.\n";
			return false;
		}
		preview.CommitFrame(1000);
		preview.camera.position = QVector3D(4.0f, 5.0f, 6.0f);
		if (preview.GetPreviousCamera().position != QVector3D(1.0f, 2.0f, 3.0f) ||
			std::abs(preview.GetFrameTime(1100) - 0.1f) > 0.0001f || preview.frameIndex != 1)
		{
			std::cerr << "Previous-frame camera/time changed before rendering completed.\n";
			return false;
		}
		preview.customSmoothHistory.insert("test", 0.5);
		preview.ResetFrameHistory();
		if (preview.hasPreviousFrame || preview.frameIndex != 0 || !preview.customSmoothHistory.isEmpty() ||
			preview.GetPreviousCamera().position != preview.camera.position || !preview.isValid)
		{
			std::cerr << "Color-history invalidation retained old camera/smoother data or invalidated the current capture.\n";
			return false;
		}
		preview.camera.position = QVector3D(1.0f, 2.0f, 3.0f);
		CppProject::ShaderPackSceneInput& exportedFrame = cache.Select(202, false);
		if (exportedFrame.isValid)
		{
			std::cerr << "A new target inherited another view's scene inputs.\n";
			return false;
		}
		exportedFrame.camera.position = QVector3D(7.0f, 8.0f, 9.0f);
		exportedFrame.isValid = true;
		CppProject::ShaderPackSceneInput& completedPreview = cache.Select(101, true);
		if (!completedPreview.isValid || completedPreview.camera.position != QVector3D(1.0f, 2.0f, 3.0f))
		{
			std::cerr << "Completed high-quality samples lost their captured camera or depth validity.\n";
			return false;
		}
		if (cache.Select(202, false).isValid || !cache.Select(101, true).isValid)
		{
			std::cerr << "Resetting export inputs also invalidated a different preview.\n";
			return false;
		}
		cache.Release(101);
		if (cache.Select(101, true).isValid)
		{
			std::cerr << "A released surface retained stale scene inputs.\n";
			return false;
		}
		return true;
	}

	// Copies actual depth/stencil samples, checks depth conversion, and verifies caller GL state restoration.
	bool RunSceneDepthGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QOpenGLFramebufferObject nativeFramebuffer(4, 4, QOpenGLFramebufferObject::CombinedDepthStencil);
		if (!nativeFramebuffer.bind())
		{
			return false;
		}
		functions.glDepthMask(GL_TRUE);
		functions.glDisable(GL_SCISSOR_TEST);
		functions.glClearDepth(1.0);
		functions.glClear(GL_DEPTH_BUFFER_BIT);
		functions.glEnable(GL_SCISSOR_TEST);
		functions.glScissor(0, 0, 2, 4);
		functions.glClearDepth(0.75);
		functions.glClear(GL_DEPTH_BUFFER_BIT);
		functions.glClearDepth(1.0);
		functions.glViewport(3, 4, 10, 12);
		functions.glEnable(GL_DEPTH_TEST);
		functions.glEnable(GL_BLEND);
		functions.glEnable(GL_CULL_FACE);
		functions.glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
		functions.glActiveTexture(GL_TEXTURE2);
		GLint originalProgram = 0;
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &originalProgram);

		CppProject::ShaderPackSceneDepth sceneDepth;
		QString error;
		if (!sceneDepth.Capture(nativeFramebuffer.handle(), QSize(4, 4), error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		GLint readFramebuffer = 0;
		GLint drawFramebuffer = 0;
		GLint viewport[4] = {};
		GLint activeTexture = 0;
		GLint restoredProgram = 0;
		GLboolean colorWrite[4] = {};
		GLboolean depthWrite = GL_FALSE;
		functions.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
		functions.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFramebuffer);
		functions.glGetIntegerv(GL_VIEWPORT, viewport);
		functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
		functions.glGetIntegerv(GL_CURRENT_PROGRAM, &restoredProgram);
		functions.glGetBooleanv(GL_COLOR_WRITEMASK, colorWrite);
		functions.glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
		bool hasRestoredState = readFramebuffer == static_cast<GLint>(nativeFramebuffer.handle()) &&
			drawFramebuffer == readFramebuffer && viewport[0] == 3 && viewport[1] == 4 &&
			viewport[2] == 10 && viewport[3] == 12 && activeTexture == GL_TEXTURE2 &&
			colorWrite[0] == GL_FALSE && colorWrite[1] == GL_TRUE && colorWrite[2] == GL_FALSE &&
			colorWrite[3] == GL_TRUE && depthWrite == GL_TRUE &&
			originalProgram != 0 && restoredProgram == originalProgram;
		hasRestoredState = hasRestoredState && functions.glIsEnabled(GL_DEPTH_TEST) &&
			functions.glIsEnabled(GL_BLEND) && functions.glIsEnabled(GL_CULL_FACE) && functions.glIsEnabled(GL_SCISSOR_TEST);
		if (!hasRestoredState)
		{
			std::cerr << "Scene depth capture did not restore caller GL state.\n";
			return false;
		}
		GLuint inspectionFramebuffer = 0;
		functions.glGenFramebuffers(1, &inspectionFramebuffer);
		functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, inspectionFramebuffer);
		functions.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneDepth.GetTextureId(), 0);
		functions.glReadBuffer(GL_COLOR_ATTACHMENT0);
		float depthPixels[16] = {};
		functions.glReadPixels(0, 0, 4, 4, GL_RED, GL_FLOAT, depthPixels);
		functions.glDeleteFramebuffers(1, &inspectionFramebuffer);
		for (int pixelIndex = 0; pixelIndex < 16; pixelIndex++)
		{
			float expectedDepth = pixelIndex % 4 < 2 ? 0.5f : 1.0f;
			if (std::abs(depthPixels[pixelIndex] - expectedDepth) > 0.00001f)
			{
				std::cerr << "Native scene depth was not copied and remapped correctly.\n";
				return false;
			}
		}
		if (sceneDepth.Capture(0, QSize(4, 4), error) || sceneDepth.GetTextureId() != 0)
		{
			std::cerr << "Failed scene capture exposed an earlier frame's depth.\n";
			return false;
		}
		functions.glDisable(GL_SCISSOR_TEST);
		functions.glDisable(GL_DEPTH_TEST);
		functions.glDisable(GL_CULL_FACE);
		functions.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		functions.glActiveTexture(GL_TEXTURE0);
		GLenum depthTestError = functions.glGetError();
		if (depthTestError != GL_NO_ERROR)
		{
			std::cerr << "Scene depth test OpenGL error: " << depthTestError << '\n';
			return false;
		}
		return true;
	}

	// Checks directive validation and independent attachment flips without a graphics context.
	bool RunRoutingTests()
	{
		using namespace CppProject;
		ShaderPackRouteCandidate legacyRoute = ShaderPackRouting::Parse("DRAWBUFFERS", "03N9");
		ShaderPackRouteCandidate modernRoute = ShaderPackRouting::Parse("RENDERTARGETS", "11,12,15");
		if (!legacyRoute.error.isEmpty() || legacyRoute.attachments != QVector<int>({0, 3, -1, 9}) ||
			!modernRoute.error.isEmpty() || modernRoute.attachments != QVector<int>({11, 12, 15}))
		{
			std::cerr << "Logical attachment routing parsing failed.\n";
			return false;
		}
		const QStringList invalidRoutes = { "0,0", "16", "-1", "0,,1", "", "0,+1", "0, 1" };
		for (const QString& invalidRoute : invalidRoutes)
		{
			if (ShaderPackRouting::Parse("RENDERTARGETS", invalidRoute).error.isEmpty())
			{
				std::cerr << "Invalid attachment route accepted: " << invalidRoute.toStdString() << '\n';
				return false;
			}
		}

		ShaderPackAttachmentState state;
		state.CommitWrites({0, 3});
		state.CommitWrites({0});
		if (state.GetReadBank(0) != 1 || state.GetReadBank(3) != 0 || state.GetReadBank(13) != -1)
		{
			std::cerr << "A pass lost an untouched attachment or flipped an unwritten bank.\n";
			return false;
		}
		state.CommitWrites({13, -1, 3});
		if (state.GetReadBank(0) != 1 || state.GetReadBank(3) != 1 || state.GetReadBank(13) != 0 ||
			state.GetWriteBank(0) == state.GetReadBank(0))
		{
			std::cerr << "Attachment ping-pong selected an input bank for writing.\n";
			return false;
		}
		return true;
	}

	// Renders three MRT passes and verifies noncontiguous targets, disabled outputs, and retained inputs.
	bool RunAttachmentGpuSequence(QOpenGLFunctions_3_3_Core& functions)
	{
		const QVector<QString> fragmentSources = {
			"/* DRAWBUFFERS:03 */\n"
			"layout(location = 0) out vec4 sceneColor;\n"
			"layout(location = 1) out vec4 auxiliaryColor;\n"
			"// Writes distinct colors to logical attachments zero and three.\n"
			"void main()\n{\n"
			"    sceneColor = vec4(1.0, 0.0, 0.0, 1.0);\n"
			"    auxiliaryColor = vec4(0.25, 0.5, 0.75, 1.0);\n}\n",
			"/* DRAWBUFFERS:0 */\n"
			"uniform sampler2D inputThree;\n"
			"layout(location = 0) out vec4 sceneColor;\n"
			"// Reads attachment three and changes only attachment zero.\n"
			"void main()\n{\n"
			"    vec3 previousColor = texture(inputThree, vec2(0.5)).rgb;\n"
			"    sceneColor = vec4(previousColor * 0.5, 1.0);\n}\n",
			"/* RENDERTARGETS: 13,N,3 */\n"
			"uniform sampler2D inputZero;\n"
			"uniform sampler2D inputThree;\n"
			"layout(location = 0) out vec4 highAttachment;\n"
			"layout(location = 1) out vec4 disabledAttachment;\n"
			"layout(location = 2) out vec4 auxiliaryColor;\n"
			"// Reads the retained attachment and the preceding pass without texture feedback.\n"
			"void main()\n{\n"
			"    highAttachment = texture(inputThree, vec2(0.5));\n"
			"    disabledAttachment = vec4(1.0);\n"
			"    auxiliaryColor = texture(inputZero, vec2(0.5));\n}\n"
		};
		const QVector<QVector<int>> expectedRoutes = { {0, 3}, {0}, {13, -1, 3} };
		std::array<std::array<std::unique_ptr<QOpenGLFramebufferObject>, 16>, 2> banks;
		CppProject::ShaderPackAttachmentState state;
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		for (int passIndex = 0; passIndex < fragmentSources.size(); passIndex++)
		{
			QString fragmentSource = fragmentSources[passIndex];
			QVector<CppProject::ShaderPackRouteCandidate> candidates = CppProject::ShaderPackRouting::Instrument(fragmentSource);
			QOpenGLShaderProgram program;
			QString vertexSource = "#version 330 core\n"
				"// Generates a fullscreen triangle; outputs clip position from the vertex index.\n"
				"void main()\n{\n"
				"    vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
				"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
			if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
				!program.addShaderFromSourceCode(QOpenGLShader::Fragment, "#version 330 core\n" + fragmentSource) ||
				!program.link() || !program.bind())
			{
				functions.glDeleteVertexArrays(1, &vertexArray);
				std::cerr << program.log().toStdString() << '\n';
				return false;
			}
			QVector<int> route;
			for (const CppProject::ShaderPackRouteCandidate& candidate : candidates)
			{
				if (program.uniformLocation(candidate.uniformName) >= 0)
				{
					route = candidate.attachments;
				}
			}
			if (route != expectedRoutes[passIndex])
			{
				functions.glDeleteVertexArrays(1, &vertexArray);
				return false;
			}
			QVector<GLuint> writeTextures;
			QVector<GLenum> drawBuffers;
			for (int attachmentIndex : route)
			{
				if (attachmentIndex < 0)
				{
					writeTextures.append(0);
					drawBuffers.append(GL_NONE);
					continue;
				}
				int writeBank = state.GetWriteBank(attachmentIndex);
				auto& framebuffer = banks[writeBank][attachmentIndex];
				if (!framebuffer)
				{
					framebuffer = std::make_unique<QOpenGLFramebufferObject>(2, 2);
				}
				writeTextures.append(framebuffer->texture());
				drawBuffers.append(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(drawBuffers.size()));
			}
			int firstAttachment = route.first();
			int firstWriteBank = state.GetWriteBank(firstAttachment);
			banks[firstWriteBank][firstAttachment]->bind();
			for (int outputIndex = 1; outputIndex < route.size(); outputIndex++)
			{
				GLenum colorAttachment = GL_COLOR_ATTACHMENT0 + outputIndex;
				functions.glFramebufferTexture2D(GL_FRAMEBUFFER, colorAttachment, GL_TEXTURE_2D, writeTextures[outputIndex], 0);
			}
			functions.glDrawBuffers(drawBuffers.size(), drawBuffers.constData());
			if (passIndex > 0)
			{
				int inputThreeBank = state.GetReadBank(3);
				functions.glActiveTexture(GL_TEXTURE0);
				functions.glBindTexture(GL_TEXTURE_2D, banks[inputThreeBank][3]->texture());
				program.setUniformValue("inputThree", 0);
			}
			if (passIndex == 2)
			{
				int inputZeroBank = state.GetReadBank(0);
				functions.glActiveTexture(GL_TEXTURE1);
				functions.glBindTexture(GL_TEXTURE_2D, banks[inputZeroBank][0]->texture());
				program.setUniformValue("inputZero", 1);
			}
			functions.glViewport(0, 0, 2, 2);
			functions.glDrawArrays(GL_TRIANGLES, 0, 3);
			state.CommitWrites(route);
		}
		functions.glDeleteVertexArrays(1, &vertexArray);
		const QVector<int> checkedAttachments = {0, 3, 13};
		for (int attachmentIndex : checkedAttachments)
		{
			int readBank = state.GetReadBank(attachmentIndex);
			banks[readBank][attachmentIndex]->bind();
			functions.glReadBuffer(GL_COLOR_ATTACHMENT0);
			uchar pixel[4] = {};
			functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
			int expectedRed = attachmentIndex == 13 ? 64 : 32;
			int expectedGreen = attachmentIndex == 13 ? 128 : 64;
			int expectedBlue = attachmentIndex == 13 ? 191 : 96;
			bool hasExpectedColor = std::abs(static_cast<int>(pixel[0]) - expectedRed) <= 1 &&
				std::abs(static_cast<int>(pixel[1]) - expectedGreen) <= 1 &&
				std::abs(static_cast<int>(pixel[2]) - expectedBlue) <= 1 && pixel[3] == 255;
			if (!hasExpectedColor || functions.glGetError() != GL_NO_ERROR)
			{
				std::cerr << "GPU attachment preservation failed for colortex" << attachmentIndex << '\n';
				return false;
			}
		}
		functions.glActiveTexture(GL_TEXTURE0);
		return true;
	}

	// Tests reflected comma declarations, sampler parameters, native UVs, and mixed shadow/color units.
	bool RunUniformGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QString fragmentSource =
			"uniform float viewWidth, viewHeight;\n"
			"uniform sampler2D texture;\n"
			"uniform sampler2DShadow shadowTexture;\n"
			"#if 0\nuniform samplerCube inactiveSampler;\n#endif\n"
			"layout(location = 0) out vec4 pixelColor;\n"
			"// Samples an input sampler parameter with native GLSL coordinates.\n"
			"vec4 ReadScene(sampler2D sourceTexture, vec2 coordinates)\n{\n"
			"    return texture2D(sourceTexture, coordinates);\n}\n"
			"// Writes the source pixel multiplied by a depth comparison.\n"
			"void main()\n{\n"
			"    vec2 coordinates = gl_FragCoord.xy / vec2(viewWidth, viewHeight);\n"
			"    float visibility = texture(shadowTexture, vec3(coordinates, 0.5));\n"
			"    vec4 output = ReadScene(texture, coordinates);\n"
			"    pixelColor = output * visibility;\n}\n";
		CppProject::ShaderPackGL::PrepareLegacyCode(fragmentSource);
		QOpenGLShaderProgram program;
		QString vertexSource = "#version 330 core\n"
			"// Generates a fullscreen triangle; takes the vertex index and outputs clip position.\n"
			"void main()\n{\n"
			"    vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
			"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, "#version 330 core\n" + fragmentSource) ||
			!program.link() || !program.bind())
		{
			std::cerr << program.log().toStdString() << '\n';
			return false;
		}
		QVector<CppProject::ShaderPackUniform> uniforms;
		QString reflectionError;
		if (!CppProject::ShaderPackGL::ReflectUniforms(program, uniforms, reflectionError))
		{
			std::cerr << reflectionError.toStdString() << '\n';
			return false;
		}
		QMap<QString, QString> reflectedTypes;
		for (const CppProject::ShaderPackUniform& uniform : uniforms)
		{
			reflectedTypes.insert(uniform.name, uniform.typeName);
		}
		if (reflectedTypes.size() != 4 || reflectedTypes.value("viewWidth") != "float" ||
			reflectedTypes.value("viewHeight") != "float" || reflectedTypes.value("miPackTexture") != "sampler2D" ||
			reflectedTypes.value("shadowTexture") != "sampler2DShadow")
		{
			std::cerr << "Active uniform reflection failed on comma declarations or sampler parameters.\n";
			return false;
		}

		QOpenGLFramebufferObject framebuffer(2, 2);
		if (!framebuffer.bind())
		{
			return false;
		}
		const uchar sourcePixels[] = {
			255, 0, 0, 255, 0, 255, 0, 255,
			0, 0, 255, 255, 255, 255, 255, 255
		};
		GLuint sceneTexture = 0;
		functions.glGenTextures(1, &sceneTexture);
		functions.glActiveTexture(GL_TEXTURE0);
		functions.glBindTexture(GL_TEXTURE_2D, sceneTexture);
		functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, sourcePixels);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		GLuint shadowTexture = 0;
		functions.glGenTextures(1, &shadowTexture);
		functions.glActiveTexture(GL_TEXTURE1);
		functions.glBindTexture(GL_TEXTURE_2D, shadowTexture);
		float clearDepth = 1.0f;
		functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 1, 1, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &clearDepth);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
		program.setUniformValue("miPackTexture", 0);
		program.setUniformValue("shadowTexture", 1);
		program.setUniformValue("viewWidth", 2.0f);
		program.setUniformValue("viewHeight", 2.0f);
		GLuint vertexArray = 0;
		functions.glGenVertexArrays(1, &vertexArray);
		functions.glBindVertexArray(vertexArray);
		functions.glViewport(0, 0, 2, 2);
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		uchar resultPixels[16] = {};
		functions.glReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, resultPixels);
		functions.glDeleteVertexArrays(1, &vertexArray);
		functions.glDeleteTextures(1, &sceneTexture);
		functions.glDeleteTextures(1, &shadowTexture);
		functions.glActiveTexture(GL_TEXTURE0);
		for (int byteIndex = 0; byteIndex < 16; byteIndex++)
		{
			if (resultPixels[byteIndex] != sourcePixels[byteIndex])
			{
				std::cerr << "Native pack UV sampling or mixed sampler rendering changed source pixels.\n";
				return false;
			}
		}
		// Keep the caller program alive/bound while depth capture tests state restoration.
		bool hasValidSceneDepth = RunSceneDepthGpuTests(functions);
		bool hasValidConditions = RunConditionGpuTests(functions);
		bool hasValidProjection = RunFiniteProjectionGpuTests(functions);
		bool hasValidFormats = RunFormatGpuTests(functions);
		bool hasValidMipmaps = RunMipmapGpuTests(functions);
		bool hasValidGeometry = RunGeometryAdapterGpuTests(functions);
		bool hasValidAlphaTests = RunAlphaTestGpuTests(functions);
		bool hasValidGeometrySampling = RunGeometrySamplingGpuTests(functions);
		program.release();
		bool hasValidNativeGeometry = hasValidGeometry && hasValidAlphaTests && hasValidGeometrySampling;
		return hasValidSceneDepth && hasValidConditions && hasValidProjection && hasValidFormats && hasValidMipmaps && hasValidNativeGeometry && functions.glGetError() == GL_NO_ERROR;
	}

	// Compiles routing probes on the actual GPU and checks that default-false probes preserve pixels.
	bool RunRoutingGpuTests()
	{
		QSurfaceFormat format;
		format.setVersion(3, 3);
		format.setProfile(QSurfaceFormat::CoreProfile);
		QOpenGLContext context;
		context.setFormat(format);
		if (!context.create())
		{
			std::cerr << "Could not create the routing test OpenGL context.\n";
			return false;
		}
		QOffscreenSurface surface;
		surface.setFormat(context.format());
		surface.create();
		if (!surface.isValid() || !context.makeCurrent(&surface))
		{
			std::cerr << "Could not activate the routing test OpenGL surface.\n";
			return false;
		}
		QOpenGLFunctions_3_3_Core functions;
		if (!functions.initializeOpenGLFunctions())
		{
			return false;
		}

		const QVector<QString> routeSources = {
			"#define USE_HDR 1\n#if 0\n/* RENDERTARGETS: 99 */\n#endif\n"
			"#if defined(USE_HDR) && USE_HDR == 1\n/* RENDERTARGETS: 3,13 */\n"
			"#else\n/* DRAWBUFFERS:01 */\n#endif\n",
			"#define USE_HDR 0\n#if USE_HDR\n/* DRAWBUFFERS:03 */\n"
			"#elif !USE_HDR\n/* DRAWBUFFERS:01 */\n#else\n/* DRAWBUFFERS:2 */\n#endif\n",
			"#if 0\n/* DRAWBUFFERS:3 */\n#endif\n",
			"/* DRAWBUFFERS:0 */\n/* RENDERTARGETS: 15 */\n"
		};
		const QVector<QVector<int>> expectedRoutes = { {3, 13}, {0, 1}, {}, {15} };
		for (int caseIndex = 0; caseIndex < routeSources.size(); caseIndex++)
		{
			QString fragmentSource = routeSources[caseIndex] +
				"layout(location = 0) out vec4 pixelColor;\n"
				"// Writes a constant RGBA value; takes no inputs.\n"
				"void main()\n{\n    pixelColor = vec4(0.25, 0.5, 0.75, 1.0);\n}\n";
			QVector<CppProject::ShaderPackRouteCandidate> candidates = CppProject::ShaderPackRouting::Instrument(fragmentSource);
			QOpenGLShaderProgram program;
			QString vertexSource = "#version 330 core\n"
				"// Generates a fullscreen triangle from the vertex index; outputs clip position.\n"
				"void main()\n{\n"
				"    vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
				"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
			if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
				!program.addShaderFromSourceCode(QOpenGLShader::Fragment, "#version 330 core\n" + fragmentSource) ||
				!program.link() || !program.bind())
			{
				std::cerr << program.log().toStdString() << '\n';
				return false;
			}
			QVector<int> actualRoute;
			for (const CppProject::ShaderPackRouteCandidate& candidate : candidates)
			{
				if (program.uniformLocation(candidate.uniformName) >= 0)
				{
					if (!candidate.error.isEmpty())
					{
						std::cerr << "The GPU activated an invalid, disabled route.\n";
						return false;
					}
					actualRoute = candidate.attachments;
				}
			}
			if (actualRoute != expectedRoutes[caseIndex])
			{
				std::cerr << "GPU preprocessing selected the wrong attachment route.\n";
				return false;
			}

			QOpenGLFramebufferObject framebuffer(2, 2);
			if (!framebuffer.bind())
			{
				return false;
			}
			GLuint vertexArray = 0;
			functions.glGenVertexArrays(1, &vertexArray);
			functions.glBindVertexArray(vertexArray);
			functions.glViewport(0, 0, 2, 2);
			functions.glDrawArrays(GL_TRIANGLES, 0, 3);
			uchar pixel[4] = {};
			functions.glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
			functions.glDeleteVertexArrays(1, &vertexArray);
			bool hasExpectedColor = pixel[0] >= 63 && pixel[0] <= 65 && pixel[1] >= 127 &&
				pixel[1] <= 129 && pixel[2] >= 190 && pixel[2] <= 192 && pixel[3] == 255;
			if (!hasExpectedColor || functions.glGetError() != GL_NO_ERROR)
			{
				std::cerr << "Routing instrumentation changed the rendered pixels.\n";
				return false;
			}
		}
		if (!RunAttachmentGpuSequence(functions) || !RunUniformGpuTests(functions) || !RunTextureGpuTests(functions))
		{
			return false;
		}
		std::cout << "GPU routing, MRT retention, uniform reflection, native sampling, and scene depth tests passed.\n";
		return true;
	}

	// Adds one in-memory source file to a ZIP archive.
	bool AddArchiveEntry(zip_t* archive, const QString& entryName, const QByteArray& entryData, QString& error)
	{
		QByteArray entryNameUtf8 = entryName.toUtf8();
		zip_source_t* source = zip_source_buffer(archive, entryData.constData(), entryData.size(), 0);
		if (!source)
		{
			error = "Could not allocate a ZIP source for " + entryName;
			return false;
		}

		zip_int64_t entryIndex = zip_file_add(archive, entryNameUtf8.constData(), source, ZIP_FL_OVERWRITE);
		if (entryIndex < 0)
		{
			zip_source_free(source);
			error = "Could not add a ZIP entry for " + entryName;
			return false;
		}

		return true;
	}

	// Creates a small shader pack archive containing stages and nested includes.
	bool CreateTestArchive(const QString& archivePath, QString& error)
	{
		QByteArray archivePathUtf8 = archivePath.toUtf8();
		int zipErrorCode = 0;
		zip_t* archive = zip_open(archivePathUtf8.constData(), ZIP_CREATE | ZIP_TRUNCATE, &zipErrorCode);
		if (!archive)
		{
			error = "Could not create a test ZIP archive.";
			return false;
		}

		QMap<QString, QByteArray> entries;
		entries.insert("shaders/shaders.properties", "# test pack\nprogram.world0/final.enabled=true\n");
		entries.insert("shaders/final.vsh", "void main() {}\n");
		entries.insert("shaders/final.fsh", "void main() {}\n");
		entries.insert("shaders/world-1/composite.vsh", "void main() {}\n");
		entries.insert("shaders/world-1/composite.fsh", "void main() {}\n");
		entries.insert("shaders/world0/final.vsh", "#version 120\n#include \"/lib/shared.glsl\"\nvoid main() { gl_Position = gl_Vertex; }\n");
		entries.insert("shaders/world0/final.fsh", "#include \"/lib/shared.glsl\"\nvoid main() { gl_FragColor = vec4(1.0); }\n");
		entries.insert("shaders/world0/shadow.gsh", "void main() {}\n");
		entries.insert("shaders/world0/shadowcomp.csh", "#version 430\nvoid main() {}\n");
		entries.insert("shaders/world0/deferred.tcs", "void main() {}\n");
		entries.insert("shaders/world0/deferred.tesh", "void main() {}\n");
		entries.insert("shaders/world0/cycle_test.fsh", "#include \"/lib/cycle_a.glsl\"\n");
		entries.insert("shaders/world0/path_test.fsh", "#include \"/../outside.glsl\"\n");
		entries.insert("shaders/lib/shared.glsl", "vec4 sharedPackFunction() { return vec4(1.0); }\n");
		entries.insert("shaders/lib/cycle_a.glsl", "#include \"/lib/cycle_b.glsl\"\n");
		entries.insert("shaders/lib/cycle_b.glsl", "#include \"/lib/cycle_a.glsl\"\n");
		const ushort lutValues[] = {0x0102, 4096, 65535, 8192, 16384, 32768, 100, 200, 300};
		entries.insert("shaders/textures/lut.bin", QByteArray(reinterpret_cast<const char*>(lutValues), sizeof(lutValues)));
		entries.insert("shaders/textures/volume.bin", QByteArray::fromHex("0001020304050607"));
		QImage image(2, 2, QImage::Format_RGBA8888);
		image.setPixelColor(0, 0, QColor(255, 0, 0));
		image.setPixelColor(1, 0, QColor(0, 255, 0));
		image.setPixelColor(0, 1, QColor(0, 0, 255));
		image.setPixelColor(1, 1, QColor(255, 255, 255));
		QByteArray imageBytes;
		QBuffer imageBuffer(&imageBytes);
		imageBuffer.open(QIODevice::WriteOnly);
		if (!image.save(&imageBuffer, "PNG"))
		{
			zip_discard(archive);
			error = "Could not encode the shared texture fixture.";
			return false;
		}
		entries.insert("shaders/textures/checker.png", imageBytes);
		entries.insert("shaders/textures/checker.png.mcmeta", "{\"texture\":{\"blur\":false,\"clamp\":true}}\n");

		for (auto entry = entries.constBegin(); entry != entries.constEnd(); ++entry)
		{
			if (!AddArchiveEntry(archive, entry.key(), entry.value(), error))
			{
				zip_discard(archive);
				return false;
			}
		}

		if (zip_close(archive) != 0)
		{
			zip_discard(archive);
			error = "Could not write the test ZIP archive.";
			return false;
		}

		return true;
	}

	bool RunTextureGpuTests(QOpenGLFunctions_3_3_Core& functions)
	{
		QTemporaryDir temporaryDirectory;
		QString error;
		QString archivePath = temporaryDirectory.filePath("shader-pack-tests.zip");
		CppProject::ShaderPackSource source;
		if (!temporaryDirectory.isValid() || !CreateTestArchive(archivePath, error) || !source.Open(archivePath, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		GLint originalPackAlignment = 0;
		functions.glGetIntegerv(GL_PACK_ALIGNMENT, &originalPackAlignment);
		functions.glPixelStorei(GL_PACK_ALIGNMENT, 1);
		GLint originalUnpackBuffer = 0;
		functions.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &originalUnpackBuffer);
		GLuint unpackBuffer = 0;
		functions.glGenBuffers(1, &unpackBuffer);
		functions.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer);
		functions.glBufferData(GL_PIXEL_UNPACK_BUFFER, 16, nullptr, GL_STATIC_DRAW);
		const GLenum unpackNames[] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_IMAGE_HEIGHT,
			GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_IMAGES, GL_UNPACK_SWAP_BYTES, GL_UNPACK_LSB_FIRST};
		const GLint sentinelUnpack[] = {8, 9, 10, 1, 2, 3, GL_TRUE, GL_TRUE};
		GLint originalUnpack[8] = {};
		for (int unpackIndex = 0; unpackIndex < 8; unpackIndex++)
		{
			functions.glGetIntegerv(unpackNames[unpackIndex], &originalUnpack[unpackIndex]);
			functions.glPixelStorei(unpackNames[unpackIndex], sentinelUnpack[unpackIndex]);
		}
		CppProject::ShaderPackTexture texture;
		if (!texture.Load(source, "textures/lut.bin TEXTURE_2D RGB16 3 1 RGB UNSIGNED_SHORT", error))
		{
			std::cerr << "Raw LUT upload failed: " << error.toStdString() << '\n';
			return false;
		}
		GLint restoredUnpackBuffer = 0;
		functions.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &restoredUnpackBuffer);
		if (restoredUnpackBuffer != static_cast<GLint>(unpackBuffer))
		{
			std::cerr << "Custom texture upload lost the caller's unpack buffer.\n";
			return false;
		}
		for (int unpackIndex = 0; unpackIndex < 8; unpackIndex++)
		{
			GLint restoredValue = 0;
			functions.glGetIntegerv(unpackNames[unpackIndex], &restoredValue);
			if (restoredValue != sentinelUnpack[unpackIndex])
			{
				std::cerr << "Custom texture upload did not restore pixel unpack state.\n";
				return false;
			}
		}
		functions.glBindTexture(GL_TEXTURE_2D, texture.textureId);
		ushort lutPixels[9] = {};
		functions.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_SHORT, lutPixels);
		if (lutPixels[0] != 0x0102 || lutPixels[2] != 65535 || lutPixels[8] != 300 ||
			!texture.MatchesSampler("sampler2D") || texture.MatchesSampler("usampler2D"))
		{
			std::cerr << "Raw RGB16 data or sampler numeric class changed during upload.\n";
			return false;
		}
		if (!texture.Load(source, "textures/volume.bin TEXTURE_3D R8 2 2 2 RED UNSIGNED_BYTE", error) ||
			texture.target != GL_TEXTURE_3D || !texture.MatchesSampler("sampler3D"))
		{
			std::cerr << "Raw volume upload failed: " << error.toStdString() << '\n';
			return false;
		}
		functions.glBindTexture(GL_TEXTURE_3D, texture.textureId);
		uchar volumePixels[8] = {};
		functions.glGetTexImage(GL_TEXTURE_3D, 0, GL_RED, GL_UNSIGNED_BYTE, volumePixels);
		for (int voxelIndex = 0; voxelIndex < 8; voxelIndex++)
		{
			if (volumePixels[voxelIndex] != voxelIndex)
			{
				std::cerr << "Raw volume layers changed byte order.\n";
				return false;
			}
		}
		const QStringList targetSpecifications = {
			"textures/volume.bin TEXTURE_1D R8 8 RED UNSIGNED_BYTE",
			"textures/volume.bin TEXTURE_RECTANGLE R8 4 2 RED UNSIGNED_BYTE"
		};
		for (const QString& specification : targetSpecifications)
		{
			if (!texture.Load(source, specification, error))
			{
				std::cerr << error.toStdString() << '\n';
				return false;
			}
		}
		if (!texture.Load(source, "textures/checker.png", error) || texture.hasLinearFilter || !texture.hasClamp)
		{
			std::cerr << "Image upload or mcmeta filtering/wrapping failed: " << error.toStdString() << '\n';
			return false;
		}
		functions.glBindTexture(GL_TEXTURE_2D, texture.textureId);
		uchar imagePixels[16] = {};
		functions.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, imagePixels);
		if (imagePixels[0] != 255 || imagePixels[1] != 0 || imagePixels[8] != 0 || imagePixels[10] != 255)
		{
			std::cerr << "Archive image rows were incorrectly flipped.\n";
			return false;
		}
		if (!texture.GenerateNoise(17, error) || texture.width != 17 || texture.height != 17 ||
			!texture.hasLinearFilter || texture.hasClamp || !texture.MatchesSampler("sampler2D"))
		{
			std::cerr << "Generated noise allocation or sampling metadata failed: " << error.toStdString() << '\n';
			return false;
		}
		functions.glBindTexture(GL_TEXTURE_2D, texture.textureId);
		QByteArray noisePixels(17 * 17 * 3, '\0');
		functions.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, noisePixels.data());
		GLint noiseMinFilter = 0;
		GLint noiseMagFilter = 0;
		GLint noiseWrap = 0;
		functions.glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &noiseMinFilter);
		functions.glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &noiseMagFilter);
		functions.glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, &noiseWrap);
		if (static_cast<uchar>(noisePixels[0]) != 31 || static_cast<uchar>(noisePixels[1]) != 62 ||
			static_cast<uchar>(noisePixels[2]) != 93 || noisePixels.count('\0') == noisePixels.size() ||
			noiseMinFilter != GL_LINEAR || noiseMagFilter != GL_LINEAR || noiseWrap != GL_REPEAT)
		{
			std::cerr << "Generated OptiFine noise pixels, filtering, or repeat wrapping differ from the expected contract.\n";
			return false;
		}
		if (!texture.GenerateNoise(17, error))
		{
			return false;
		}
		functions.glBindTexture(GL_TEXTURE_2D, texture.textureId);
		QByteArray repeatedNoise(noisePixels.size(), '\0');
		functions.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, repeatedNoise.data());
		if (repeatedNoise != noisePixels || texture.GenerateNoise(0, error) || texture.textureId != 0)
		{
			std::cerr << "Noise generation changed between loads or accepted a zero-sized image.\n";
			return false;
		}
		GLint noiseUnpackBuffer = 0;
		functions.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &noiseUnpackBuffer);
		if (noiseUnpackBuffer != static_cast<GLint>(unpackBuffer))
		{
			std::cerr << "Generated noise lost the caller's pixel unpack buffer.\n";
			return false;
		}
		const QStringList invalidSpecifications = {
			"textures/volume.bin TEXTURE_3D R8 2 2 3 RED UNSIGNED_BYTE",
			"textures/volume.bin TEXTURE_2D R8 -1 8 RED UNSIGNED_BYTE",
			"textures/volume.bin TEXTURE_2D R8 2 4 RED_INTEGER UNSIGNED_BYTE",
			"../outside.png"
		};
		for (const QString& specification : invalidSpecifications)
		{
			if (texture.Load(source, specification, error) || texture.textureId != 0 || error.isEmpty())
			{
				std::cerr << "Invalid raw texture payload/layout/path was accepted.\n";
				return false;
			}
		}
		functions.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, originalUnpackBuffer);
		functions.glDeleteBuffers(1, &unpackBuffer);
		for (int unpackIndex = 0; unpackIndex < 8; unpackIndex++)
		{
			functions.glPixelStorei(unpackNames[unpackIndex], originalUnpack[unpackIndex]);
		}
		functions.glPixelStorei(GL_PACK_ALIGNMENT, originalPackAlignment);
		return functions.glGetError() == GL_NO_ERROR;
	}

	// Finds a named shader program in the indexed test pack.
	const CppProject::ShaderPackProgram* FindProgram(const CppProject::ShaderPackSource& source, const QString& name)
	{
		for (const CppProject::ShaderPackProgram& program : source.GetPrograms())
		{
			if (program.name == name)
			{
				return &program;
			}
		}

		return nullptr;
	}

	// Validates stage indexing, include expansion, cycle detection, and path containment.
	bool RunArchiveTests()
	{
		QTemporaryDir temporaryDirectory;
		if (!temporaryDirectory.isValid())
		{
			std::cerr << "Could not create a temporary shader-pack test directory.\n";
			return false;
		}

		QString archivePath = temporaryDirectory.filePath("shader-pack-tests.zip");
		QString error;
		if (!CreateTestArchive(archivePath, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}

		CppProject::ShaderPackSource source;
		if (!source.Open(archivePath, error))
		{
			std::cerr << error.toStdString() << '\n';
			return false;
		}
		if (source.GetShaderDirectory() != "shaders" || source.GetPrograms().size() != 8)
		{
			std::cerr << "Shader-pack root or stage indexing failed.\n";
			return false;
		}
		CppProject::ShaderPackProperties properties;
		QString condition;
		if (!source.ContainsSource("shaders.properties") || source.ContainsSource("../outside.glsl") ||
			source.ContainsSource("missing.glsl") || !properties.Load(source, error) ||
			!properties.FindProgramCondition("final", "world0", condition) || condition != "true")
		{
			std::cerr << "Program conditions could not be loaded from the indexed archive.\n";
			return false;
		}

		const CppProject::ShaderPackProgram* finalProgram = source.FindProgram("final", "world0");
		const CppProject::ShaderPackProgram* rootFinalProgram = source.FindProgram("final", "world1");
		if (!finalProgram || finalProgram->world != "world0" ||
			!rootFinalProgram || !rootFinalProgram->world.isEmpty() ||
			source.FindProgram("composite", "world0") != nullptr ||
			source.FindProgram("missing", "world0") != nullptr)
		{
			std::cerr << "Dimension overrides or root fallback selected the wrong program.\n";
			return false;
		}
		const CppProject::ShaderPackProgram* computeProgram = FindProgram(source, "shadowcomp");
		if (!finalProgram || !finalProgram->HasGraphicsStages() || !computeProgram || !computeProgram->HasComputeStage())
		{
			std::cerr << "Graphics or compute stage indexing failed.\n";
			return false;
		}

		QByteArray expandedSource;
		if (!source.ExpandIncludes(finalProgram->vertexPath, expandedSource, error) ||
			!expandedSource.contains("sharedPackFunction"))
		{
			std::cerr << "Nested shader include expansion failed: " << error.toStdString() << '\n';
			return false;
		}

		if (source.ExpandIncludes("world0/cycle_test.fsh", expandedSource, error) || !error.contains("cycle"))
		{
			std::cerr << "Shader include cycle detection failed.\n";
			return false;
		}

		if (source.ExpandIncludes("world0/path_test.fsh", expandedSource, error) || !error.contains("escapes"))
		{
			std::cerr << "Shader include path containment failed.\n";
			return false;
		}

		return true;
	}

	// Loads every stage in a supplied shader pack and expands its include tree.
	bool RunPackSourceTest(const QString& archivePath)
	{
		CppProject::ShaderPackSource source;
		QString error;
		if (!source.Open(archivePath, error))
		{
			std::cerr << archivePath.toStdString() << ": " << error.toStdString() << '\n';
			return false;
		}

		qint64 stageCount = 0;
		qint64 includeCount = 0;
		for (const CppProject::ShaderPackProgram& program : source.GetPrograms())
		{
			const QString stagePaths[] = {
				program.vertexPath,
				program.tessellationControlPath,
				program.tessellationEvaluationPath,
				program.geometryPath,
				program.fragmentPath,
				program.computePath
			};

			for (const QString& stagePath : stagePaths)
			{
				if (stagePath.isEmpty())
				{
					continue;
				}

				QByteArray expandedSource;
				if (!source.ExpandIncludes(stagePath, expandedSource, error))
				{
					std::cerr << archivePath.toStdString() << " [" << stagePath.toStdString() << "]: " << error.toStdString() << '\n';
					return false;
				}
				stageCount++;
				includeCount += expandedSource.count("#include");
			}
		}

		std::cout << archivePath.toStdString()
			<< ": programs=" << source.GetPrograms().size()
			<< ", worlds=" << source.GetWorlds().join(',').toStdString()
			<< ", stages=" << stageCount
			<< ", remaining-includes=" << includeCount
			<< '\n';
		return stageCount > 0 && includeCount == 0;
	}
}

// Runs the archive unit tests and any shader-pack paths supplied on the command line.
int main(int argc, char* argv[])
{
	bool hasGpuTests = false;
	for (int argumentIndex = 1; argumentIndex < argc; argumentIndex++)
	{
		if (QString::fromLocal8Bit(argv[argumentIndex]) == "--gpu")
		{
			hasGpuTests = true;
		}
	}
	std::unique_ptr<QCoreApplication> application;
	if (hasGpuTests)
	{
		application = std::make_unique<QGuiApplication>(argc, argv);
	}
	else
	{
		application = std::make_unique<QCoreApplication>(argc, argv);
	}
	if (!RunArchiveTests() || !RunRoutingTests() || !RunCameraTests() || !RunEnvironmentTests() || !RunSceneCacheTests() ||
		!RunPropertiesTests() || !RunCustomUniformTests() || !RunConnectedTextureRulesTests())
	{
		return 1;
	}

	if (hasGpuTests && !RunRoutingGpuTests())
	{
		return 1;
	}
	QStringList arguments = application->arguments();
	arguments.removeFirst();
	arguments.removeAll("--gpu");
	for (const QString& archivePath : arguments)
	{
		if (!RunPackSourceTest(archivePath))
		{
			return 1;
		}
	}

	std::cout << "Shader-pack source tests passed.\n";
	return 0;
}
