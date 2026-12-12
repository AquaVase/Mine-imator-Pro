#include "ShaderPackGL.hpp"

#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QRegularExpression>
#include <QSet>
#include <QMap>

#include <algorithm>
#include <cmath>

namespace
{
	// Returns whether an unescaped final backslash continues a Java property physical line.
	bool HasPropertyContinuation(QString line)
	{
		if (line.endsWith('\r'))
		{
			line.chop(1);
		}
		int trailingBackslashes = 0;
		for (int characterIndex = line.size() - 1; characterIndex >= 0 && line[characterIndex] == '\\'; characterIndex--)
		{
			trailingBackslashes++;
		}
		return trailingBackslashes % 2 == 1;
	}

	// Removes GLSL comments from one physical line while retaining block-comment state.
	QString StripShaderComments(const QString& line, bool& isInBlockComment)
	{
		QString result;
		bool isInString = false;
		bool hasStringEscape = false;
		for (int characterIndex = 0; characterIndex < line.size(); characterIndex++)
		{
			QChar character = line[characterIndex];
			QChar following = characterIndex + 1 < line.size() ? line[characterIndex + 1] : QChar();
			if (isInBlockComment)
			{
				if (character == '*' && following == '/')
				{
					isInBlockComment = false;
					result += "  ";
					characterIndex++;
				}
				else
				{
					result += ' ';
				}
				continue;
			}
			if (isInString)
			{
				result += character;
				if (hasStringEscape)
				{
					hasStringEscape = false;
				}
				else if (character == '\\')
				{
					hasStringEscape = true;
				}
				else if (character == '"')
				{
					isInString = false;
				}
				continue;
			}
			if (character == '/' && following == '/')
			{
				break;
			}
			if (character == '/' && following == '*')
			{
				isInBlockComment = true;
				result += "  ";
				characterIndex++;
				continue;
			}
			if (character == '"')
			{
				isInString = true;
			}
			result += character;
		}
		return result;
	}

	// Retains option definitions and their conditional structure, excluding program code and #error.
	QString BuildConditionDefinitions(const QString& source, const QSet<QString>& expressionNames,
		QSet<QString>& switchOptions)
	{
		QString definitions;
		bool isInBlockComment = false;
		bool isContinuedDirective = false;
		static const QRegularExpression switchDefinition(
			"^\\s*(?://\\s*)?#\\s*define\\s+([A-Za-z_]\\w*)\\s*(?://.*)?$");
		static const QRegularExpression directive(
			"^\\s*#\\s*(define|undef|if|ifdef|ifndef|elif|else|endif)\\b");
		static const QRegularExpression constantDefinition(
			"^\\s*const\\s+(bool|int|float)\\s+([A-Za-z_]\\w*)\\s*=\\s*[^;]+;\\s*$");
		for (const QString& line : source.split('\n'))
		{
			if (!isInBlockComment)
			{
				QRegularExpressionMatch switchMatch = switchDefinition.match(line);
				if (switchMatch.hasMatch())
				{
					switchOptions.insert(switchMatch.captured(1));
				}
			}
			QString cleanLine = StripShaderComments(line, isInBlockComment);
			if (isContinuedDirective || directive.match(cleanLine).hasMatch())
			{
				definitions += cleanLine + '\n';
				isContinuedDirective = cleanLine.trimmed().endsWith('\\');
				continue;
			}
			QRegularExpressionMatch constantMatch = constantDefinition.match(cleanLine);
			if (constantMatch.hasMatch() && expressionNames.contains(constantMatch.captured(2)))
			{
				definitions += cleanLine + '\n';
			}
		}
		return definitions;
	}

	// Restores a live caller's program after linking the temporary condition probe.
	struct ProgramBindingGuard
	{
		// Reads the current program from the supplied current-context functions.
		explicit ProgramBindingGuard(QOpenGLFunctions* functions) : functions(functions)
		{
			functions->glGetIntegerv(GL_CURRENT_PROGRAM, &program);
		}
		// Restores the saved program after the temporary program has been destroyed.
		~ProgramBindingGuard()
		{
			functions->glUseProgram(program);
		}
		QOpenGLFunctions* functions;
		GLint program = 0;
	};
}

namespace CppProject
{
	void ShaderPackGL::OverrideOptionValue(QString& source, const QString& name, const QString& value)
	{
		// Anchor to physical preprocessor lines so comments, references, and similarly named options stay intact.
		QString escapedName = QRegularExpression::escape(name);
		QRegularExpression definition("(^[\\t ]*#[\\t ]*define[\\t ]+" + escapedName + "[\\t ]+)[^\\s/]+",
			QRegularExpression::MultilineOption);
		source.replace(definition, "\\1" + value);
	}

	bool ShaderPackGL::PrepareFiniteProjection(QString& source)
	{
		// Match only the unguarded project-then-divide helper; its local variable is reused without altering other math.
		QRegularExpression helper(
			"(vec3\\s+project_and_divide\\s*\\(\\s*mat4\\s+\\w+\\s*,\\s*vec3\\s+\\w+\\s*\\)\\s*\\{"
			"\\s*vec4\\s+(\\w+)\\s*=\\s*project\\([^;]+;)(\\s*return\\s+\\2\\.xyz\\s*/\\s*\\2\\.w\\s*;\\s*\\})");
		QRegularExpressionMatch match = helper.match(source);
		if (!match.hasMatch())
		{
			return false;
		}
		QString positionName = match.captured(2);
		QString guard = "\n    // A point at the eye plane has no projected coordinate; reject its temporal history.\n"
			"    if (abs(" + positionName + ".w) < 0.00000001)\n    {\n"
			"        return vec3(3.0, 3.0, 0.0);\n    }\n";
		QString replacement = match.captured(1) + guard + match.captured(3);
		source.replace(match.capturedStart(), match.capturedLength(), replacement);
		return true;
	}

	QString ShaderPackGL::PrepareComputeSource(QString source)
	{
		QRegularExpression version("^\\s*#version[^\\n]*\\n");
		source.remove(version);
		const QStringList names = {"workGroups", "workGroupsRender"};
		for (const QString& name : names)
		{
			QString type = name == "workGroups" ? "ivec3" : "vec2";
			QRegularExpression declaration("(^\\s*const\\s+" + type + "\\s+" + name + "\\s*=[^;]+;)",
				QRegularExpression::MultilineOption);
			source.replace(declaration, "\\1\n#define miPackHas_" + name + "\n");
		}
		QRegularExpression mainDeclaration("\\bvoid\\s+main\\s*\\(\\s*(?:void\\s*)?\\)");
		source.replace(mainDeclaration, "void miPackComputeMain()");
		source += "\n#ifdef miPackHas_workGroups\nuniform ivec3 miPackDispatchSize = workGroups;\n"
			"uniform int miPackFixedDispatch = 1;\n#else\nuniform ivec3 miPackDispatchSize = ivec3(0);\n"
			"uniform int miPackFixedDispatch = 0;\n#endif\n"
			"#ifdef miPackHas_workGroupsRender\nuniform vec2 miPackDispatchScale = workGroupsRender;\n"
			"#else\nuniform vec2 miPackDispatchScale = vec2(1.0);\n#endif\n"
			"// Keeps the active dispatch declarations reflected; the host validates them before execution.\n"
			"void main()\n{\n"
			"    if (miPackFixedDispatch < 0 || any(lessThan(miPackDispatchSize, ivec3(0))) ||\n"
			"        any(lessThan(miPackDispatchScale, vec2(0.0))))\n    {\n        return;\n    }\n"
			"    miPackComputeMain();\n}\n";
		return "#version 430\n" + CreateMacroHeader() + source;
	}

	bool ShaderPackGL::FindColorFormat(const QString& name, ColorFormat& format)
	{
		// Pixel transfer types may differ from storage precision; OpenGL performs the conversion.
		static const QMap<QString, GLint> storageFormats = {
			{"R8", GL_R8}, {"RG8", GL_RG8}, {"RGB8", GL_RGB8}, {"RGBA8", GL_RGBA8},
			{"R16", GL_R16}, {"RG16", GL_RG16}, {"RGB16", GL_RGB16}, {"RGBA16", GL_RGBA16},
			{"R8_SNORM", GL_R8_SNORM}, {"RG8_SNORM", GL_RG8_SNORM}, {"RGB8_SNORM", GL_RGB8_SNORM}, {"RGBA8_SNORM", GL_RGBA8_SNORM},
			{"R16_SNORM", GL_R16_SNORM}, {"RG16_SNORM", GL_RG16_SNORM}, {"RGB16_SNORM", GL_RGB16_SNORM}, {"RGBA16_SNORM", GL_RGBA16_SNORM},
			{"R16F", GL_R16F}, {"RG16F", GL_RG16F}, {"RGB16F", GL_RGB16F}, {"RGBA16F", GL_RGBA16F},
			{"R32F", GL_R32F}, {"RG32F", GL_RG32F}, {"RGB32F", GL_RGB32F}, {"RGBA32F", GL_RGBA32F},
			{"R8I", GL_R8I}, {"RG8I", GL_RG8I}, {"RGB8I", GL_RGB8I}, {"RGBA8I", GL_RGBA8I},
			{"R16I", GL_R16I}, {"RG16I", GL_RG16I}, {"RGB16I", GL_RGB16I}, {"RGBA16I", GL_RGBA16I},
			{"R32I", GL_R32I}, {"RG32I", GL_RG32I}, {"RGB32I", GL_RGB32I}, {"RGBA32I", GL_RGBA32I},
			{"R8UI", GL_R8UI}, {"RG8UI", GL_RG8UI}, {"RGB8UI", GL_RGB8UI}, {"RGBA8UI", GL_RGBA8UI},
			{"R16UI", GL_R16UI}, {"RG16UI", GL_RG16UI}, {"RGB16UI", GL_RGB16UI}, {"RGBA16UI", GL_RGBA16UI},
			{"R32UI", GL_R32UI}, {"RG32UI", GL_RG32UI}, {"RGB32UI", GL_RGB32UI}, {"RGBA32UI", GL_RGBA32UI},
			{"R3_G3_B2", GL_R3_G3_B2}, {"RGB5_A1", GL_RGB5_A1}, {"RGB10_A2", GL_RGB10_A2},
			{"R11F_G11F_B10F", GL_R11F_G11F_B10F}, {"RGB9_E5", GL_RGB9_E5}
		};
		auto storage = storageFormats.constFind(name);
		if (storage == storageFormats.constEnd())
		{
			return false;
		}
		format = ColorFormat();
		format.internalFormat = storage.value();
		format.isUnsigned = name.endsWith("UI");
		format.isInteger = format.isUnsigned || name.endsWith('I');
		format.pixelFormat = format.isInteger ? GL_RGBA_INTEGER : GL_RGBA;
		if (format.isInteger)
		{
			format.pixelType = format.isUnsigned ? GL_UNSIGNED_INT : GL_INT;
		}
		return true;
	}

	bool ShaderPackGL::ReadColorFormats(const QString& source, QHash<int, ColorFormat>& formats,
		QString& error, const QString& glslVersion)
	{
		ColorMetadata metadata;
		bool hasReadMetadata = ReadColorMetadata(source, metadata, error, glslVersion);
		formats = metadata.formats;
		return hasReadMetadata;
	}

	bool ShaderPackGL::ReadColorMetadata(const QString& source, ColorMetadata& metadata,
		QString& error, const QString& glslVersion)
	{
		metadata = ColorMetadata();
		struct MetadataCandidate
		{
			int attachmentIndex = -1;
			QString uniformName;
			QString kind;
			QString type;
			QString error;
		};
		QVector<MetadataCandidate> candidates;
		QMap<GLint, ColorFormat> formatValues;
		QString formatDefinitions;
		// Format metadata uses symbolic GL names, which are not built into GLSL.
		const QStringList prefixes = {"R", "RG", "RGB", "RGBA"};
		const QStringList suffixes = {"8", "16", "8_SNORM", "16_SNORM", "16F", "32F", "8I", "16I", "32I", "8UI", "16UI", "32UI"};
		QStringList formatNames = {"R3_G3_B2", "RGB5_A1", "RGB10_A2", "R11F_G11F_B10F", "RGB9_E5"};
		for (const QString& prefix : prefixes)
		{
			for (const QString& suffix : suffixes)
			{
				formatNames.append(prefix + suffix);
			}
		}
		for (const QString& name : formatNames)
		{
			ColorFormat format;
			if (FindColorFormat(name, format))
			{
				formatDefinitions += "#define " + name + " " + QString::number(format.internalFormat) + '\n';
				formatValues.insert(format.internalFormat, format);
			}
		}
		static const QRegularExpression declaration("^\\s*const\\s+(int|bool|vec4)\\s+(colortex[0-9]+|gcolor|gdepth|gnormal|composite|gaux[1-4])(Format|MipmapEnabled|ClearColor|Clear)\\s*=\\s*([^;]+);\\s*(?://.*)?$");
		static const QRegularExpression directive("^\\s*#\\s*(define|undef|if|ifdef|ifndef|elif|else|endif)\\b");
		const QStringList legacyNames = {"gcolor", "gdepth", "gnormal", "composite", "gaux1", "gaux2", "gaux3", "gaux4"};
		QString declarations;
		bool isInBlockComment = false;
		bool isContinuedDirective = false;
		for (const QString& line : source.split('\n'))
		{
			QString cleanLine = StripShaderComments(line, isInBlockComment);
			if (isContinuedDirective || directive.match(cleanLine).hasMatch())
			{
				declarations += cleanLine + '\n';
				isContinuedDirective = cleanLine.trimmed().endsWith('\\');
				continue;
			}
			// OptiFine intentionally recognizes these standalone const lines inside /* ... */.
			QRegularExpressionMatch match = declaration.match(line);
			if (!match.hasMatch())
			{
				continue;
			}
			MetadataCandidate candidate;
			QString attachmentName = match.captured(2);
			candidate.kind = match.captured(3);
			candidate.type = match.captured(1);
			candidate.attachmentIndex = legacyNames.indexOf(attachmentName);
			if (attachmentName.startsWith("colortex"))
			{
				candidate.attachmentIndex = attachmentName.mid(8).toInt();
			}
			// OptiFine 1.20.1 has 16 color slots; other-engine extension metadata is ignored.
			if (candidate.attachmentIndex < 0 || candidate.attachmentIndex >= 16)
			{
				continue;
			}
			QString expectedType = "bool";
			if (candidate.kind == "Format")
			{
				expectedType = "int";
			}
			else if (candidate.kind == "ClearColor")
			{
				expectedType = "vec4";
			}
			if (candidate.type != expectedType)
			{
				// Defer rejection until the driver selects this branch; inactive metadata has no effect.
				candidate.error = "Invalid color metadata type for " + attachmentName + candidate.kind;
				candidate.type = expectedType;
			}
			candidate.uniformName = "miPackMetadata" + QString::number(candidates.size());
			candidates.append(candidate);
			declarations += "#define miPackHasFormat" + candidate.uniformName + "\n"
				"uniform " + candidate.type + " " + candidate.uniformName + " = " + match.captured(4) + ";\n";
		}
		if (candidates.isEmpty())
		{
			return true;
		}
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Color metadata requires a current OpenGL context.";
			return false;
		}
		QString versionHeader = "#version " + glslVersion + '\n';
		QString vertexSource = versionHeader + CreateMacroHeader() + formatDefinitions + declarations;
		vertexSource += "// Keeps active format initializers observable to the driver.\nvoid main()\n{\n"
			"    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n";
		for (const MetadataCandidate& candidate : candidates)
		{
			QString observedValue = candidate.uniformName;
			if (candidate.type == "vec4")
			{
				observedValue = "dot(" + observedValue + ", vec4(1.0))";
			}
			vertexSource += "#ifdef miPackHasFormat" + candidate.uniformName + "\n"
				"    gl_Position.x += float(" + observedValue + ");\n#endif\n";
		}
		vertexSource += "}\n";
		QString fragmentSource = versionHeader + "out vec4 miPackColor;\n"
			"// Completes the format probe without executing a pack stage.\n"
			"void main()\n{\n    miPackColor = vec4(1.0);\n}\n";
		ProgramBindingGuard bindingGuard(context->functions());
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource) || !program.link())
		{
			error = "Could not read color metadata: " + program.log();
			return false;
		}
		for (const MetadataCandidate& candidate : candidates)
		{
			GLint location = program.uniformLocation(candidate.uniformName);
			if (location < 0)
			{
				continue;
			}
			if (!candidate.error.isEmpty())
			{
				error = candidate.error;
				metadata = ColorMetadata();
				return false;
			}
			if (candidate.kind == "ClearColor")
			{
				GLfloat color[4] = {};
				context->functions()->glGetUniformfv(program.programId(), location, color);
				metadata.clearColors.insert(candidate.attachmentIndex, QVector4D(color[0], color[1], color[2], color[3]));
				continue;
			}
			GLint storageFormat = 0;
			context->functions()->glGetUniformiv(program.programId(), location, &storageFormat);
			if (candidate.kind == "Clear" || candidate.kind == "MipmapEnabled")
			{
				QHash<int, bool>& flags = candidate.kind == "Clear" ? metadata.clearEnabled : metadata.mipmapEnabled;
				flags.insert(candidate.attachmentIndex, storageFormat != 0);
				continue;
			}
			if (!formatValues.contains(storageFormat))
			{
				error = "Unsupported color attachment format enum: " + QString::number(storageFormat);
				metadata = ColorMetadata();
				return false;
			}
			metadata.formats.insert(candidate.attachmentIndex, formatValues.value(storageFormat));
		}
		return true;
	}

	bool ShaderPackGL::GenerateColorMipmaps(GLuint textureId, bool isInteger, QString& error)
	{
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context || textureId == 0)
		{
			error = "Mipmap generation requires a current OpenGL context and a valid texture.";
			return false;
		}
		QOpenGLFunctions* functions = context->functions();
		GLint previousTexture = 0;
		functions->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		functions->glBindTexture(GL_TEXTURE_2D, textureId);
		GLint minFilter = isInteger ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
		functions->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
		functions->glGenerateMipmap(GL_TEXTURE_2D);
		GLenum graphicsError = functions->glGetError();
		functions->glBindTexture(GL_TEXTURE_2D, previousTexture);
		if (graphicsError != GL_NO_ERROR)
		{
			error = "Could not generate shader-pack mipmaps: OpenGL enum " + QString::number(graphicsError);
			return false;
		}
		return true;
	}

	void ShaderPackGL::PrepareLegacyCode(QString& source)
	{
		// These future-reserved words appear as ordinary local identifiers in older packs.
		source.replace(QRegularExpression("\\boutput\\b"), "miPackOutput");
		source.replace(QRegularExpression("\\binput\\b"), "miPackInput");
		QRegularExpression legacyTextureUniform("\\buniform\\s+sampler2D\\s+texture\\s*;");
		if (source.contains(legacyTextureUniform))
		{
			// Legacy packs may name a sampler 'texture'; core GLSL uses that name for sampling.
			// Keep function calls intact while renaming references to the sampler value.
			source.replace(QRegularExpression("\\btexture\\b(?!\\s*\\()"), "miPackTexture");
		}
		// Word boundaries leave custom names intact; GLSL samples pack render targets directly.
		source.replace(QRegularExpression("\\btexture2D\\s*\\("), "texture(");
		source.replace(QRegularExpression("\\btexture2DLod\\s*\\("), "textureLod(");
		source.replace(QRegularExpression("\\btexture2DProj\\s*\\("), "textureProj(");
		source.replace(QRegularExpression("\\btexture2DGradARB\\s*\\("), "textureGrad(");
	}

	bool ShaderPackGL::ReadShadowSettings(const QString& source, int& resolution, float& distance,
		QString& error, const QString& glslVersion, float* sunPathRotation)
	{
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Shadow metadata requires a current OpenGL context.";
			return false;
		}
		QSet<QString> switches;
		QString definitions = BuildConditionDefinitions(source, {"shadowMapResolution", "shadowDistance", "sunPathRotation"}, switches);
		const QStringList names = {"shadowMapResolution", "shadowDistance", "sunPathRotation"};
		for (const QString& name : names)
		{
			QRegularExpression declaration("(^\\s*const\\s+(?:int|float)\\s+" + name + "\\s*=[^;]+;)", QRegularExpression::MultilineOption);
			definitions.replace(declaration, "\\1\n#define miPackHas_" + name + "\n");
		}
		QString header = "#version " + glslVersion + "\n";
		QString vertex = header + CreateMacroHeader() + definitions +
			"#ifdef miPackHas_shadowMapResolution\nuniform int miPackResolution = int(shadowMapResolution);\n"
			"#else\nuniform int miPackResolution = 1024;\n#endif\n"
			"#ifdef miPackHas_shadowDistance\nuniform float miPackDistance = float(shadowDistance);\n"
			"#else\nuniform float miPackDistance = 160.0;\n#endif\n"
			"#ifdef miPackHas_sunPathRotation\nuniform float miPackSunPath = float(sunPathRotation);\n"
			"#else\nuniform float miPackSunPath = 0.0;\n#endif\n"
			"// Keeps active metadata initializers available to uniform readback.\n"
			"void main()\n{\n    gl_Position = vec4(float(miPackResolution), miPackDistance, miPackSunPath, 1.0);\n}\n";
		QString fragment = header + "out vec4 color;\n// Completes the metadata probe without pack side effects.\n"
			"void main()\n{\n    color = vec4(1.0);\n}\n";
		ProgramBindingGuard guard(context->functions());
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program.link())
		{
			error = "Shadow metadata: " + program.log();
			return false;
		}
		context->functions()->glGetUniformiv(program.programId(), program.uniformLocation("miPackResolution"), &resolution);
		context->functions()->glGetUniformfv(program.programId(), program.uniformLocation("miPackDistance"), &distance);
		float pathRotation = 0.0f;
		context->functions()->glGetUniformfv(program.programId(), program.uniformLocation("miPackSunPath"), &pathRotation);
		if (sunPathRotation)
		{
			*sunPathRotation = pathRotation;
		}
		GLint maximumSize = 0;
		context->functions()->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximumSize);
		if (resolution < 1 || resolution > maximumSize || !std::isfinite(distance) || distance <= 0.0f || !std::isfinite(pathRotation))
		{
			error = "The shader pack requested an invalid shadow resolution or distance.";
			return false;
		}
		return true;
	}

	bool ShaderPackGL::ReadNoiseResolution(const QString& source, int& resolution, QString& error, const QString& glslVersion)
	{
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Noise metadata requires a current OpenGL context.";
			return false;
		}
		QSet<QString> switches;
		QString definitions = BuildConditionDefinitions(source, {"noiseTextureResolution"}, switches);
		QRegularExpression declaration("(^\\s*const\\s+int\\s+noiseTextureResolution\\s*=[^;]+;)", QRegularExpression::MultilineOption);
		definitions.replace(declaration, "\\1\n#define miPackHasNoiseResolution\n");
		QString header = "#version " + glslVersion + "\n";
		QString vertex = header + CreateMacroHeader() + definitions +
			"#ifdef miPackHasNoiseResolution\nuniform int miPackNoiseSize = noiseTextureResolution;\n"
			"uniform int miPackHasNoise = 1;\n#else\nuniform int miPackNoiseSize = 0;\n"
			"uniform int miPackHasNoise = 0;\n#endif\n"
			"// Retains the active constant and its presence for driver reflection without executing pack code.\n"
			"void main()\n{\n    gl_Position = vec4(float(miPackNoiseSize), float(miPackHasNoise), 0.0, 1.0);\n}\n";
		QString fragment = header + "out vec4 color;\n"
			"// Completes the metadata reflection probe.\nvoid main()\n{\n    color = vec4(1.0);\n}\n";
		ProgramBindingGuard guard(context->functions());
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program.link())
		{
			error = "Noise metadata: " + program.log() + DescribeCompileErrorSource(vertex, program.log());
			return false;
		}
		GLint hasDeclaration = 0;
		context->functions()->glGetUniformiv(program.programId(), program.uniformLocation("miPackHasNoise"), &hasDeclaration);
		if (hasDeclaration == 0)
		{
			return true;
		}
		GLint declaredSize = 0;
		GLint maximumSize = 0;
		context->functions()->glGetUniformiv(program.programId(), program.uniformLocation("miPackNoiseSize"), &declaredSize);
		context->functions()->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximumSize);
		if (declaredSize < 1 || declaredSize > maximumSize)
		{
			error = "The shader pack requested an invalid noise texture resolution.";
			return false;
		}
		resolution = declaredSize;
		return true;
	}

	void ShaderPackGL::PrepareGeometryFragment(QString& source)
	{
		const QMap<QString, QString> functions = {{"texture", "miPackSample"}, {"textureLod", "miPackSampleLod"},
			{"textureGrad", "miPackSampleGrad"}};
		for (auto function = functions.constBegin(); function != functions.constEnd(); ++function)
		{
			// Only native albedo samplers use native atlas wrapping; pack color/noise buffers keep their domain.
			QRegularExpression call("\\b" + function.key() + "\\s*\\(\\s*(miPackTexture|gtexture|tex)\\s*,");
			source.replace(call, function.value() + "(\\1,");
		}
		const QStringList materialSamplers = {"normals", "specular"};
		for (const QString& sampler : materialSamplers)
		{
			QString rect = sampler == "normals" ? "miPackNormalUvRect" : "miPackSpecularUvRect";
			for (auto function = functions.constBegin(); function != functions.constEnd(); ++function)
			{
				QRegularExpression call("\\b" + function.key() + "\\s*\\(\\s*" + sampler + "\\s*,");
				QString replacement = function.value() + "Material(" + sampler + ", " + rect + ",";
				source.replace(call, replacement);
			}
		}
		QString header = "uniform vec4 miPackUvRect;\nuniform bool miPackRepeat;\n"
			"uniform vec4 miPackNormalUvRect;\nuniform vec4 miPackSpecularUvRect;\n"
			"// Converts an interpolated atlas coordinate to a repeated coordinate inside the same native tile.\n"
			"vec2 miPackWrapUv(vec2 coordinate)\n{\n"
			"    if (!miPackRepeat)\n    {\n        return coordinate;\n    }\n"
			"    vec2 origin = vec2(miPackUvRect.x, 1.0 - miPackUvRect.y);\n"
			"    vec2 scale = vec2(miPackUvRect.z, -miPackUvRect.w);\n"
			"    vec2 localCoordinate = (coordinate - origin) / scale;\n"
			"    return origin + fract(localCoordinate) * scale;\n}\n"
			"// Samples wrapped albedo with gradients from the continuous coordinate to avoid seam mip artifacts.\n"
			"vec4 miPackSample(sampler2D sourceTexture, vec2 coordinate)\n{\n"
			"    return textureGrad(sourceTexture, miPackWrapUv(coordinate), dFdx(coordinate), dFdy(coordinate));\n}\n"
			"// Applies an explicit LOD bias while retaining the unwrapped derivatives.\n"
			"vec4 miPackSample(sampler2D sourceTexture, vec2 coordinate, float bias)\n{\n"
			"    float gradientScale = exp2(bias);\n"
			"    return textureGrad(sourceTexture, miPackWrapUv(coordinate), dFdx(coordinate) * gradientScale, dFdy(coordinate) * gradientScale);\n}\n"
			"// Samples wrapped albedo at the requested absolute mip level.\n"
			"vec4 miPackSampleLod(sampler2D sourceTexture, vec2 coordinate, float level)\n{\n"
			"    return textureLod(sourceTexture, miPackWrapUv(coordinate), level);\n}\n"
			"// Retains explicitly supplied gradients for parallax and other pack material sampling.\n"
			"vec4 miPackSampleGrad(sampler2D sourceTexture, vec2 coordinate, vec2 gradientX, vec2 gradientY)\n{\n"
			"    return textureGrad(sourceTexture, miPackWrapUv(coordinate), gradientX, gradientY);\n}\n";
		header +=
			"// Converts pack albedo-atlas UVs to the independently packed native material region.\n"
			"vec2 miPackMaterialUv(vec2 coordinate, vec4 rect)\n{\n"
			"    vec2 albedoOrigin = vec2(miPackUvRect.x, 1.0 - miPackUvRect.y);\n"
			"    vec2 albedoScale = vec2(miPackUvRect.z, -miPackUvRect.w);\n"
			"    vec2 localCoordinate = (coordinate - albedoOrigin) / albedoScale;\n"
			"    if (miPackRepeat)\n    {\n        localCoordinate = fract(localCoordinate);\n    }\n"
			"    vec2 materialOrigin = vec2(rect.x, 1.0 - rect.y);\n"
			"    vec2 materialScale = vec2(rect.z, -rect.w);\n"
			"    return materialOrigin + localCoordinate * materialScale;\n}\n"
			"// Preserves continuous derivatives in the selected material atlas, including parallax sampling.\n"
			"vec4 miPackSampleGradMaterial(sampler2D sourceTexture, vec4 rect, vec2 coordinate, vec2 gradientX, vec2 gradientY)\n{\n"
			"    vec2 gradientScale = rect.zw / miPackUvRect.zw;\n"
			"    return textureGrad(sourceTexture, miPackMaterialUv(coordinate, rect), gradientX * gradientScale, gradientY * gradientScale);\n}\n"
			"// Samples a native normal or specular map using derivatives before wrapping.\n"
			"vec4 miPackSampleMaterial(sampler2D sourceTexture, vec4 rect, vec2 coordinate)\n{\n"
			"    return miPackSampleGradMaterial(sourceTexture, rect, coordinate, dFdx(coordinate), dFdy(coordinate));\n}\n"
			"// Applies a material sample's explicit mip bias to its continuous derivatives.\n"
			"vec4 miPackSampleMaterial(sampler2D sourceTexture, vec4 rect, vec2 coordinate, float bias)\n{\n"
			"    float gradientScale = exp2(bias);\n"
			"    return miPackSampleGradMaterial(sourceTexture, rect, coordinate, dFdx(coordinate) * gradientScale, dFdy(coordinate) * gradientScale);\n}\n"
			"// Samples a selected material atlas region at the requested mip level.\n"
			"vec4 miPackSampleLodMaterial(sampler2D sourceTexture, vec4 rect, vec2 coordinate, float level)\n{\n"
			"    return textureLod(sourceTexture, miPackMaterialUv(coordinate, rect), level);\n}\n";
		source = header + source;
	}

	bool ShaderPackGL::PrepareAlphaTest(QString& source, const QString& expression, QString& error)
	{
		if (expression.isEmpty())
		{
			return true;
		}
		QString firstOutput;
		if (source.contains(QRegularExpression("\\bgl_FragColor\\b")))
		{
			firstOutput = "gl_FragColor";
		}
		else if (source.contains(QRegularExpression("\\bgl_FragData\\s*\\[\\s*0\\s*\\]")))
		{
			firstOutput = "gl_FragData[0]";
		}
		else
		{
			QRegularExpression outputDeclaration("layout\\s*\\(\\s*location\\s*=\\s*0\\s*\\)\\s*out\\s+(?:vec[234]|float)\\s+(\\w+)\\s*;");
			firstOutput = outputDeclaration.match(source).captured(1);
		}
		if (firstOutput.isEmpty())
		{
			error = "Alpha testing requires a floating-point fragment output at location zero.";
			return false;
		}
		QRegularExpression mainDeclaration("\\bvoid\\s+main\\s*\\(\\s*(?:void\\s*)?\\)");
		source.replace(mainDeclaration, "void miPackAlphaMain()");
		source += "\n// Missing alpha components in floating-point color outputs have the fixed-function value one.\n"
			"float miPackGetAlpha(vec4 value)\n{\n    return value.a;\n}\n"
			"// Returns the implicit alpha for RGB outputs.\nfloat miPackGetAlpha(vec3 value)\n{\n    return 1.0;\n}\n"
			"// Returns the implicit alpha for RG outputs.\nfloat miPackGetAlpha(vec2 value)\n{\n    return 1.0;\n}\n"
			"// Returns the implicit alpha for R outputs.\nfloat miPackGetAlpha(float value)\n{\n    return 1.0;\n}\n"
			"// Applies the pack's alpha comparison to every MRT output and depth as one fragment.\n"
			"void main()\n{\n    miPackAlphaMain();\n"
			"    float miPackFragmentAlpha = miPackGetAlpha(" + firstOutput + ");\n"
			"    if (!(" + expression + "))\n    {\n        discard;\n    }\n}\n";
		return true;
	}

	bool ShaderPackGL::ReadNativeCloudVisibility(const QHash<QString, QString>& properties, const QString& optionDefaults,
		bool& hasNativeClouds, QString& error, const QString& glslVersion)
	{
		hasNativeClouds = properties.value("clouds") != "off";
		if (!hasNativeClouds)
		{
			return true;
		}
		// BSL exposes 0=off, 1/2=shader clouds, 3=vanilla; CLOUD_BASE distinguishes this convention.
		QString visibilityOptions = optionDefaults + "\n#if defined(CLOUDS) && defined(CLOUD_BASE)\n"
			"#define miPackNativeClouds (CLOUDS == 3)\n"
			"#elif defined(VOLUMETRIC_CLOUDS)\n#define miPackNativeClouds false\n"
			"#else\n#define miPackNativeClouds true\n#endif\n";
		return EvaluateProgramCondition("miPackNativeClouds", visibilityOptions, hasNativeClouds, error, glslVersion);
	}

	void ShaderPackGL::PrepareGeometryVertex(QString& source)
	{
		QString position = "miPackNativePosition()";
		QString normal = "miPackDirection(mat3(miPackNormalMatrix) * in_Normal, vec3(0.0, 0.0, 1.0))";
		QString tangent = "vec4(miPackDirection(mat3(miPackModelMatrix) * in_Tangent, vec3(1.0, 0.0, 0.0)), 1.0)";
		QString textureCoordinate = "vec4(miPackUvRect.x + in_TextureCoord.x * miPackUvRect.z, "
			"1.0 - miPackUvRect.y - in_TextureCoord.y * miPackUvRect.w, 0.0, 1.0)";
		const QMap<QString, QString> attributes = {{"mc_Entity", "miPackEntity"},
			{"mc_midTexCoord", textureCoordinate}, {"at_tangent", tangent},
			{"at_velocity", "vec4(0.0)"}, {"at_midBlock", "vec4(0.0)"},
			{"vaPosition", "vec4(miPackNativePosition().xyz + miPackCameraPosition, 1.0)"},
			{"vaNormal", "vec4(" + normal + ", 0.0)"}, {"vaColor", "in_Colour * miPackTint"},
			{"vaUV0", textureCoordinate}};
		for (auto attribute = attributes.constBegin(); attribute != attributes.constEnd(); ++attribute)
		{
			QString escapedName = QRegularExpression::escape(attribute.key());
			QRegularExpression declaration("\\b(?:attribute|in)\\s+(vec2|vec3|vec4)\\s+" + escapedName + "\\s*;");
			QRegularExpressionMatch match = declaration.match(source);
			QString expression = "(" + attribute.value() + ")";
			if (match.hasMatch())
			{
				QString type = match.captured(1);
				if (type == "vec2")
				{
					expression += ".xy";
				}
				else if (type == "vec3")
				{
					expression += ".xyz";
				}
				source.remove(declaration);
			}
			source.replace(QRegularExpression("\\b" + escapedName + "\\b"), expression);
		}
		source.replace(QRegularExpression("\\bftransform\\s*\\(\\s*\\)"), "(_uMatrixMVP * " + position + ")");
		source.replace(QRegularExpression("\\bgl_Vertex\\b"), position);
		source.replace(QRegularExpression("\\bgl_Normal\\b"), "(" + normal + ")");
		source.replace(QRegularExpression("\\bgl_Color\\b"), "(in_Colour * miPackTint)");
		source.replace(QRegularExpression("\\bgl_MultiTexCoord0\\b"), textureCoordinate);
		// Native meshes supply emissive intensity but no imported per-vertex Minecraft skylight channel.
		QString lightCoordinate = "vec4(in_Wave.z * 240.0, 240.0, 0.0, 1.0)";
		source.replace(QRegularExpression("\\bgl_MultiTexCoord[12]\\b"), lightCoordinate);
		source.replace(QRegularExpression("gl_TextureMatrix\\s*\\[\\s*1\\s*\\]"),
			"mat4(1.0/256.0,0.0,0.0,0.0, 0.0,1.0/256.0,0.0,0.0, "
			"0.0,0.0,1.0,0.0, 8.0/256.0,8.0/256.0,0.0,1.0)");
		QString header = "attribute vec3 in_Position;\nattribute vec2 in_TextureCoord;\n"
			"uniform mat4 miPackModelMatrix;\nuniform mat4 miPackNormalMatrix;\n"
			"uniform vec3 miPackCameraPosition;\n"
			"uniform mat4 miPackNativeAxes;\nuniform vec4 miPackWindMotion;\n"
			"uniform vec4 miPackWindDirection;\nuniform float miPackWindEnable;\n"
			"uniform vec4 miPackTint;\nuniform vec4 miPackUvRect;\nuniform vec4 miPackEntity;\n"
			"// Preserves the native terrain/object wind deformation before pack coordinate conversion.\n"
			"vec4 miPackNativePosition()\n{\n"
			"    float waveEnable = max((in_Wave.x + in_Wave.y) * miPackWindMotion.w, miPackWindEnable);\n"
			"    if (waveEnable * miPackWindMotion.z <= 0.0)\n    {\n"
			"        return miPackModelMatrix * vec4(in_Position, 1.0);\n    }\n"
			"    float time = miPackWindMotion.x;\n    float speed = miPackWindMotion.y;\n"
			"    float horizontalWeight = max(in_Wave.x * miPackWindMotion.w, miPackWindEnable);\n"
			"    float verticalWeight = max(in_Wave.y * miPackWindMotion.w, miPackWindEnable);\n"
			"    vec3 wave;\n"
			"    wave.x = sin((time + in_Position.x * 10.0 + in_Position.y + in_Position.z) * (speed / 5.0)) * horizontalWeight;\n"
			"    wave.y = sin((time + in_Position.x + in_Position.y * 10.0 + in_Position.z) * (speed / 7.5)) * horizontalWeight;\n"
			"    wave.z = sin((time + in_Position.x + in_Position.y + in_Position.z * 10.0) * (speed / 10.0)) * verticalWeight;\n"
			"    vec4 position = miPackModelMatrix * vec4(in_Position + wave * miPackWindMotion.z, 1.0);\n"
			"    float directionLength = dot(miPackWindDirection.xy, miPackWindDirection.xy);\n"
			"    if (horizontalWeight > 0.0 && directionLength > 0.00000001)\n    {\n"
			"        float strength = dot(in_Position.xy / 16.0, miPackWindDirection.xy) / directionLength;\n"
			"        float phase = (miPackWindDirection.z - strength / 3.0 - in_Position.z / 64.0) * 0.075;\n"
			"        float angle = phase * 3.14159265;\n"
			"        float noise = cos(angle) * cos(angle * 3.0) * cos(angle * 5.0) * cos(angle * 7.0) + sin(angle * 5.0) * 0.1;\n"
			"        vec3 bend = vec3(miPackWindDirection.xy * noise * miPackWindDirection.w, 0.0);\n"
			"        position.xyz += mat3(miPackNativeAxes) * bend;\n    }\n"
			"    return position;\n}\n"
			"// Returns a unit direction, using a stable fallback for missing native mesh attributes.\n"
			"vec3 miPackDirection(vec3 direction, vec3 fallbackDirection)\n{\n"
			"    float squaredLength = dot(direction, direction);\n"
			"    if (squaredLength > 0.00000001)\n    {\n"
			"        return direction * inversesqrt(squaredLength);\n    }\n"
			"    return fallbackDirection;\n}\n";
		source = header + source;
	}

	QString ShaderPackGL::CreateMacroHeader()
	{
		QString header = "#define MC_VERSION 12001\n"
			"#define MC_NORMAL_MAP\n"
			"#define MC_SPECULAR_MAP\n"
			"#define MC_RENDER_QUALITY 1.0\n"
			"#define MC_SHADOW_QUALITY 1.0\n"
			"#define MC_HAND_DEPTH 0.125\n";
		const QStringList renderStages = {"NONE", "SKY", "SUNSET", "CUSTOM_SKY", "SUN", "MOON", "STARS", "VOID",
			"TERRAIN_SOLID", "TERRAIN_CUTOUT_MIPPED", "TERRAIN_CUTOUT", "ENTITIES", "BLOCK_ENTITIES", "DESTROY",
			"OUTLINE", "DEBUG", "HAND_SOLID", "TERRAIN_TRANSLUCENT", "TRIPWIRE", "PARTICLES", "CLOUDS", "RAIN_SNOW",
			"WORLD_BORDER", "HAND_TRANSLUCENT"};
		for (int stageIndex = 0; stageIndex < renderStages.size(); stageIndex++)
		{
			header += "#define MC_RENDER_STAGE_" + renderStages[stageIndex] + " " + QString::number(stageIndex) + "\n";
		}
#if defined(Q_OS_WIN)
		header += "#define MC_OS_WINDOWS\n";
#elif defined(Q_OS_MACOS)
		header += "#define MC_OS_MAC\n";
#else
		header += "#define MC_OS_LINUX\n";
#endif
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			return header;
		}
		int version = context->format().majorVersion() * 100 + context->format().minorVersion() * 10;
		header += "#define MC_GL_VERSION " + QString::number(version) + "\n";
		QOpenGLFunctions* functions = context->functions();
		QString glslVersion = QString::fromLatin1(reinterpret_cast<const char*>(functions->glGetString(GL_SHADING_LANGUAGE_VERSION)));
		QRegularExpression versionPattern("^(\\d+)\\.(\\d+)");
		QRegularExpressionMatch versionMatch = versionPattern.match(glslVersion);
		if (versionMatch.hasMatch())
		{
			int glslVersionNumber = versionMatch.captured(1).toInt() * 100 + versionMatch.captured(2).toInt();
			header += "#define MC_GLSL_VERSION " + QString::number(glslVersionNumber) + "\n";
		}
		QString vendor = QString::fromLatin1(reinterpret_cast<const char*>(functions->glGetString(GL_VENDOR))).toLower();
		QString renderer = QString::fromLatin1(reinterpret_cast<const char*>(functions->glGetString(GL_RENDERER))).toLower();
		QString vendorMacro = "OTHER";
		if (vendor.contains("nvidia"))
		{
			vendorMacro = "NVIDIA";
		}
		else if (vendor.contains("amd") || vendor.contains("ati"))
		{
			vendorMacro = "AMD";
		}
		else if (vendor.contains("intel"))
		{
			vendorMacro = "INTEL";
		}
		else if (vendor.contains("mesa"))
		{
			vendorMacro = "MESA";
		}
		QString rendererMacro = "OTHER";
		if (renderer.contains("geforce"))
		{
			rendererMacro = "GEFORCE";
		}
		else if (renderer.contains("quadro"))
		{
			rendererMacro = "QUADRO";
		}
		else if (renderer.contains("radeon"))
		{
			rendererMacro = "RADEON";
		}
		else if (renderer.contains("intel"))
		{
			rendererMacro = "INTEL";
		}
		header += "#define MC_GL_VENDOR_" + vendorMacro + "\n";
		header += "#define MC_GL_RENDERER_" + rendererMacro + "\n";
		QList<QByteArray> extensions = context->extensions().values();
		std::sort(extensions.begin(), extensions.end());
		for (const QByteArray& extension : extensions)
		{
			header += "#define MC_" + QString::fromLatin1(extension) + "\n";
		}
		return header;
	}

	QString ShaderPackGL::DescribeCompileErrorSource(const QString& source, const QString& log)
	{
		QString context;
		QStringList lines = source.split('\n');
		QRegularExpression linePattern("\\b\\d+\\((\\d+)\\)\\s*:");
		QRegularExpressionMatchIterator matches = linePattern.globalMatch(log);
		QSet<int> reportedLines;
		while (matches.hasNext() && reportedLines.size() < 4)
		{
			int lineNumber = matches.next().captured(1).toInt();
			if (lineNumber < 1 || lineNumber > lines.size() || reportedLines.contains(lineNumber))
			{
				continue;
			}
			reportedLines.insert(lineNumber);
			context += "\n" + QString::number(lineNumber) + ": " + lines[lineNumber - 1].left(300);
			if (lineNumber < lines.size())
			{
				context += "\n" + QString::number(lineNumber + 1) + ": " + lines[lineNumber].left(300);
			}
		}
		return context;
	}

	QString ShaderPackGL::BuildOptionDefaults(const QHash<QString, QByteArray>& sources)
	{
		QMap<QString, QString> optionLines;
		QStringList paths = sources.keys();
		paths.sort();
		// OptiFine discovers options from raw lines, including disabled options and inactive branches.
		// Program-local #undef and even malformed disabled bodies must not affect their defaults.
		static const QRegularExpression switchPattern("^\\s*(//\\s*)?#\\s*define\\s+([A-Za-z_]\\w*)\\s*(?://.*)?$");
		static const QRegularExpression valuePattern("^\\s*#\\s*define\\s+([A-Za-z_]\\w*)\\s+(-?[0-9.Ff]+|[A-Za-z_]\\w*)\\s*$");
		static const QRegularExpression constantPattern("^\\s*const\\s+(bool|int|float)\\s+([A-Za-z_]\\w*)\\s*=\\s*(-?[0-9.Ff]+|true|false)\\s*;\\s*$");
		for (const QString& path : paths)
		{
			bool isInBlockComment = false;
			for (const QString& line : QString::fromUtf8(sources.value(path)).split('\n'))
			{
				bool beginsInBlockComment = isInBlockComment;
				QString cleanLine = StripShaderComments(line, isInBlockComment);
				QRegularExpressionMatch switchMatch;
				if (!beginsInBlockComment)
				{
					switchMatch = switchPattern.match(line);
				}
				QString name;
				QString declaration;
				if (switchMatch.hasMatch())
				{
					name = switchMatch.captured(2);
					QString prefix = switchMatch.captured(1).isEmpty() ? "" : "//";
					declaration = prefix + "#define " + name;
				}
				else
				{
					QRegularExpressionMatch valueMatch = valuePattern.match(cleanLine);
					QRegularExpressionMatch constantMatch = constantPattern.match(cleanLine);
					if (valueMatch.hasMatch())
					{
						name = valueMatch.captured(1);
						declaration = "#define " + name + " " + valueMatch.captured(2);
					}
					else if (constantMatch.hasMatch())
					{
						name = constantMatch.captured(2);
						declaration = cleanLine.trimmed();
					}
				}
				if (!name.isEmpty() && !name.startsWith("MC_") && !optionLines.contains(name))
				{
					// Like OptiFine, retain the first default when duplicate declarations disagree.
					optionLines.insert(name, declaration);
				}
			}
		}
		return optionLines.values().join('\n') + '\n';
	}

	bool ShaderPackGL::PreprocessProperties(const QByteArray& properties, const QString& optionDefaults,
		QByteArray& filtered, QString& error, const QString& glslVersion, bool hasPhysicalDirectives)
	{
		filtered.clear();
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Shader-pack property preprocessing requires a current OpenGL context.";
			return false;
		}
		QSet<QString> unusedSwitches;
		QString definitions = BuildConditionDefinitions(optionDefaults, {}, unusedSwitches);
		QString versionHeader = "#version " + glslVersion + "\n";
		QString vertexSource = versionHeader + CreateMacroHeader() + definitions;
		QStringList lines = QString::fromUtf8(properties).split('\n');
		QVector<int> propertyLines;
		static const QRegularExpression directive("^\\s*#\\s*(define|undef|if|ifdef|ifndef|elif|else|endif)\\b");
		bool isContinuedProperty = false;
		for (int lineIndex = 0; lineIndex < lines.size(); lineIndex++)
		{
			QString line = lines[lineIndex];
			if ((hasPhysicalDirectives || !isContinuedProperty) && directive.match(line).hasMatch())
			{
				vertexSource += line + '\n';
				continue;
			}
			QString trimmedProperty = line.trimmed();
			bool isProperty = !trimmedProperty.isEmpty() && !trimmedProperty.startsWith('#') && !trimmedProperty.startsWith('!');
			if ((hasPhysicalDirectives || !isContinuedProperty) && isProperty)
			{
				propertyLines.append(lineIndex);
				QString suffix = QString::number(lineIndex);
				vertexSource += "#define miPackHasProperty" + suffix + "\n";
			}
			// Java property comments never continue onto the next physical line.
			QString trimmedLine = line.trimmed();
			bool isComment = !isContinuedProperty && (trimmedLine.startsWith('#') || trimmedLine.startsWith('!'));
			isContinuedProperty = !isComment && HasPropertyContinuation(line);
		}
		QString fragmentSource = versionHeader + "out vec4 miPackColor;\n"
			"// Completes the property-selection probe without rendering a frame.\n"
			"void main()\n{\n    miPackColor = vec4(1.0);\n}\n";
		ProgramBindingGuard bindingGuard(context->functions());
		QSet<int> disabledLines;
		// Bound each reflection probe so large block mappings cannot exhaust vertex uniform registers.
		const int propertiesPerProbe = 256;
		for (int batchStart = 0; batchStart < propertyLines.size(); batchStart += propertiesPerProbe)
		{
			int batchEnd = std::min(batchStart + propertiesPerProbe, propertyLines.size());
			QString probeVertex = vertexSource;
			for (int propertyIndex = batchStart; propertyIndex < batchEnd; propertyIndex++)
			{
				QString suffix = QString::number(propertyLines[propertyIndex]);
				probeVertex += "uniform float miPackProperty" + suffix + ";\n";
			}
			probeVertex += "// Exposes properties selected by active macro branches in this bounded batch.\nvoid main()\n{\n"
				"    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n";
			for (int propertyIndex = batchStart; propertyIndex < batchEnd; propertyIndex++)
			{
				QString suffix = QString::number(propertyLines[propertyIndex]);
				probeVertex += "#ifdef miPackHasProperty" + suffix + "\n    gl_Position.x += miPackProperty" + suffix + ";\n#endif\n";
			}
			probeVertex += "}\n";
			QOpenGLShaderProgram program;
			if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, probeVertex) ||
				!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource) || !program.link())
			{
				error = "Could not preprocess shader-pack properties: " + program.log();
				return false;
			}
			for (int propertyIndex = batchStart; propertyIndex < batchEnd; propertyIndex++)
			{
				int lineIndex = propertyLines[propertyIndex];
				if (program.uniformLocation("miPackProperty" + QString::number(lineIndex)) < 0)
				{
					disabledLines.insert(lineIndex);
				}
			}
		}
		bool isDisabledContinuation = false;
		for (int lineIndex = 0; lineIndex < lines.size(); lineIndex++)
		{
			QString line = lines[lineIndex];
			if (hasPhysicalDirectives)
			{
				// Block mappings preprocess physical fragments before Java continuation joining.
				if (directive.match(line).hasMatch() || disabledLines.contains(lineIndex))
				{
					continue;
				}
				filtered += line.toUtf8() + '\n';
				continue;
			}
			if (disabledLines.contains(lineIndex) || isDisabledContinuation)
			{
				isDisabledContinuation = HasPropertyContinuation(line);
				continue;
			}
			filtered += line.toUtf8() + '\n';
		}
		return true;
	}

	bool ShaderPackGL::EvaluateProgramCondition(const QString& expression, const QString& expandedSource,
		bool& isEnabled, QString& error, const QString& glslVersion)
	{
		isEnabled = false;
		QString trimmedExpression = expression.trimmed();
		if (trimmedExpression == "true" || trimmedExpression == "false")
		{
			isEnabled = trimmedExpression == "true";
			return true;
		}
		if (trimmedExpression.isEmpty())
		{
			error = "An enabled-program expression is empty.";
			return false;
		}
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Program conditions require a current OpenGL context.";
			return false;
		}
		QSet<QString> expressionNames;
		QRegularExpression identifier("\\b[A-Za-z_]\\w*\\b");
		QRegularExpressionMatchIterator names = identifier.globalMatch(trimmedExpression);
		while (names.hasNext())
		{
			expressionNames.insert(names.next().captured(0));
		}
		QSet<QString> switchOptions;
		QString definitions = BuildConditionDefinitions(expandedSource, expressionNames, switchOptions);
		// These integration switches are capabilities supplied by the renderer, not configurable pack options.
		// Their macros stay absent in actual GLSL when the corresponding integration is unavailable.
		const QStringList capabilitySwitches = {"VOXY", "DISTANT_HORIZONS", "IS_IRIS", "MC_NORMAL_MAP", "MC_SPECULAR_MAP"};
		for (const QString& capability : capabilitySwitches)
		{
			switchOptions.insert(capability);
		}
		QString probeDeclarations;
		QString rewrittenExpression;
		int consumedCharacters = 0;
		names = identifier.globalMatch(trimmedExpression);
		QSet<QString> declaredSwitches;
		while (names.hasNext())
		{
			QRegularExpressionMatch nameMatch = names.next();
			QString name = nameMatch.captured(0);
			rewrittenExpression += trimmedExpression.mid(consumedCharacters, nameMatch.capturedStart() - consumedCharacters);
			if (switchOptions.contains(name))
			{
				QString alias = "miPackOption_" + name;
				rewrittenExpression += alias;
				if (!declaredSwitches.contains(name))
				{
					probeDeclarations += "#ifdef " + name + "\nconst bool " + alias + " = true;\n"
						"#else\nconst bool " + alias + " = false;\n#endif\n";
					declaredSwitches.insert(name);
				}
			}
			else
			{
				rewrittenExpression += name;
			}
			consumedCharacters = nameMatch.capturedEnd();
		}
		rewrittenExpression += trimmedExpression.mid(consumedCharacters);
		QString versionHeader = "#version " + glslVersion + "\n";
		QString vertexSource = versionHeader + CreateMacroHeader() + definitions + probeDeclarations;
		vertexSource += "const bool miPackIsEnabled = (" + rewrittenExpression + ");\n"
			"uniform bool miPackProgramEnabledProbe;\n"
			"// Exposes enabled conditions as an active uniform without executing pack code.\n"
			"void main()\n{\n"
			"    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
			"    if (miPackIsEnabled && miPackProgramEnabledProbe)\n    {\n"
			"        gl_Position.x = 1.0;\n    }\n}\n";
		QString fragmentSource = versionHeader +
			"out vec4 miPackProbeColor;\n"
			"// Keeps vertex position observable to the linker; outputs a constant fragment color.\n"
			"void main()\n{\n    miPackProbeColor = vec4(1.0);\n}\n";
		ProgramBindingGuard bindingGuard(context->functions());
		QOpenGLShaderProgram program;
		if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
			!program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource) || !program.link())
		{
			error = "Could not evaluate program condition '" + expression + "': " + program.log();
			return false;
		}
		// A constant-false condition removes the probe; true conditions retain its position branch.
		isEnabled = program.uniformLocation("miPackProgramEnabledProbe") >= 0;
		return true;
	}

	bool ShaderPackGL::ReflectUniforms(QOpenGLShaderProgram& program,
		QVector<ShaderPackUniform>& uniforms, QString& error, bool hasImageBindings)
	{
		uniforms.clear();
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Shader-pack uniform reflection requires a current OpenGL context.";
			return false;
		}
		QOpenGLFunctions* functions = context->functions();
		GLint uniformCount = 0;
		GLint maximumNameLength = 0;
		GLint maximumTextureUnits = 0;
		functions->glGetProgramiv(program.programId(), GL_ACTIVE_UNIFORMS, &uniformCount);
		functions->glGetProgramiv(program.programId(), GL_ACTIVE_UNIFORM_MAX_LENGTH, &maximumNameLength);
		functions->glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &maximumTextureUnits);
		int samplerCount = 0;
		for (GLint uniformIndex = 0; uniformIndex < uniformCount; uniformIndex++)
		{
			QByteArray uniformName(std::max(1, maximumNameLength), '\0');
			GLsizei nameLength = 0;
			GLint arraySize = 0;
			GLenum uniformType = 0;
			functions->glGetActiveUniform(program.programId(), uniformIndex, uniformName.size(),
				&nameLength, &arraySize, &uniformType, uniformName.data());
			uniformName.truncate(nameLength);
			ShaderPackUniform uniform;
			uniform.name = QString::fromUtf8(uniformName);
			if (uniform.name.endsWith("[0]"))
			{
				uniform.name.chop(3);
			}
			uniform.arraySize = arraySize;
			switch (uniformType)
			{
				case GL_INT: uniform.typeName = "int"; break;
				case GL_BOOL: uniform.typeName = "int"; break;
				case GL_FLOAT: uniform.typeName = "float"; break;
				case GL_FLOAT_VEC2: uniform.typeName = "vec2"; break;
				case GL_FLOAT_VEC3: uniform.typeName = "vec3"; break;
				case GL_FLOAT_VEC4: uniform.typeName = "vec4"; break;
				case GL_INT_VEC2: uniform.typeName = "ivec2"; break;
				case GL_INT_VEC3: uniform.typeName = "ivec3"; break;
				case GL_INT_VEC4: uniform.typeName = "ivec4"; break;
				case GL_FLOAT_MAT4: uniform.typeName = "mat4"; break;
				case GL_SAMPLER_2D: uniform.typeName = "sampler2D"; break;
				case GL_INT_SAMPLER_2D: uniform.typeName = "isampler2D"; break;
				case GL_UNSIGNED_INT_SAMPLER_2D: uniform.typeName = "usampler2D"; break;
				case GL_SAMPLER_1D: uniform.typeName = "sampler1D"; break;
				case GL_SAMPLER_3D: uniform.typeName = "sampler3D"; break;
				case GL_SAMPLER_2D_RECT: uniform.typeName = "sampler2DRect"; break;
				case GL_INT_SAMPLER_1D: uniform.typeName = "isampler1D"; break;
				case GL_INT_SAMPLER_3D: uniform.typeName = "isampler3D"; break;
				case GL_INT_SAMPLER_2D_RECT: uniform.typeName = "isampler2DRect"; break;
				case GL_UNSIGNED_INT_SAMPLER_1D: uniform.typeName = "usampler1D"; break;
				case GL_UNSIGNED_INT_SAMPLER_3D: uniform.typeName = "usampler3D"; break;
				case GL_UNSIGNED_INT_SAMPLER_2D_RECT: uniform.typeName = "usampler2DRect"; break;
				case GL_SAMPLER_2D_SHADOW: uniform.typeName = "sampler2DShadow"; break;
				case GL_IMAGE_2D: uniform.typeName = "image2D"; break;
				case GL_INT_IMAGE_2D: uniform.typeName = "iimage2D"; break;
				case GL_UNSIGNED_INT_IMAGE_2D: uniform.typeName = "uimage2D"; break;
				default:
					error = "Unsupported active shader-pack uniform type for " + uniform.name +
						": OpenGL enum " + QString::number(uniformType);
					return false;
			}
			if (uniform.typeName.contains("image") && !hasImageBindings)
			{
				error = "Image bindings are not available for this graphics stage: " + uniform.name;
				return false;
			}
			bool isSampler = uniform.typeName.contains("sampler");
			if (isSampler)
			{
				if (arraySize > 1)
				{
					error = "Shader-pack sampler arrays are not implemented: " + uniform.name;
					return false;
				}
				samplerCount++;
			}
			uniforms.append(uniform);
		}
		if (samplerCount > std::min(32, maximumTextureUnits))
		{
			error = "Shader-pack samplers exceed the renderer or GPU texture-unit limit.";
			return false;
		}
		return true;
	}
}
