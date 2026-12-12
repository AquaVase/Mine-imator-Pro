#if API_OPENGL
#undef __glext_h_
#include <qopenglext.h>

#include "Shader.hpp"
#include "Render/GraphicsApiHandler.hpp"
#include "Render/Vertex.hpp"
#include "Render/ShaderPackRouting.hpp"
#include "Render/ShaderPackGL.hpp"

#include <QSet>

namespace CppProject
{
	void Shader::LoadComputeCode(QString source)
	{
		loadError.clear();
		deleteAndReset(program);
		uniforms.clear();
		uniformNameMap.clear();
		samplerNameMap.clear();
		numUniforms = 0;
		numSamplers = 0;
		packImageAttachments.clear();
		usesRawTextures = true;
		usesPackCompute = true;
		useBatching = false;
		if (!gl43Supported || !gl43Core)
		{
			loadError = "Shader-pack compute stages require OpenGL 4.3.";
			return;
		}
		source = ShaderPackGL::PrepareComputeSource(source);
		program = new QOpenGLShaderProgram;
		if (!program->addShaderFromSourceCode(QOpenGLShader::Compute, source) || !program->link() || !program->bind())
		{
			loadError = "Compute compilation/linking: " + program->log();
			loadError += ShaderPackGL::DescribeCompileErrorSource(source, program->log());
			deleteAndReset(program);
			return;
		}
		GLint storageBlocks = 0;
		GLint uniformBlocks = 0;
		gl43Core->glGetProgramInterfaceiv(program->programId(), GL_SHADER_STORAGE_BLOCK, GL_ACTIVE_RESOURCES, &storageBlocks);
		GFX->glGetProgramiv(program->programId(), GL_ACTIVE_UNIFORM_BLOCKS, &uniformBlocks);
		if (storageBlocks > 0 || uniformBlocks > 0)
		{
			loadError = "This compute stage requires custom storage/uniform buffers that are not available yet.";
			deleteAndReset(program);
			return;
		}
		QVector<ShaderPackUniform> reflectedUniforms;
		if (!ShaderPackGL::ReflectUniforms(*program, reflectedUniforms, loadError, true))
		{
			deleteAndReset(program);
			return;
		}
		for (const ShaderPackUniform& reflected : reflectedUniforms)
		{
			bool isImage = reflected.typeName.contains("image");
			QString hostType = isImage ? "int" : reflected.typeName;
			IntType index = AddUniform(reflected.name, hostType, true, reflected.arraySize > 1, reflected.arraySize);
			uniforms[index].typeName = reflected.typeName;
			uniforms[index].glLocation = program->uniformLocation(reflected.name);
			if (isImage)
			{
				QRegularExpression imageName("^colorimg([0-9]+)$");
				QRegularExpressionMatch match = imageName.match(reflected.name);
				if (match.hasMatch())
				{
					int attachment = match.captured(1).toInt();
					if (attachment >= 0 && attachment < ShaderPackRouting::AttachmentCount)
					{
						packImageAttachments.append(attachment);
					}
				}
			}
		}
		for (const StringType& name : samplerNameMap.keys())
		{
			samplerState[samplerNameMap[name]].glLocation = uniforms[uniformNameMap[name]].glLocation;
		}
		GLint localSize[3] = {};
		GLint groups[3] = {};
		GLint hasFixedGroups = 0;
		GLfloat renderScale[2] = {};
		GFX->glGetProgramiv(program->programId(), GL_COMPUTE_WORK_GROUP_SIZE, localSize);
		GFX->glGetUniformiv(program->programId(), program->uniformLocation("miPackDispatchSize"), groups);
		GFX->glGetUniformiv(program->programId(), program->uniformLocation("miPackFixedDispatch"), &hasFixedGroups);
		GFX->glGetUniformfv(program->programId(), program->uniformLocation("miPackDispatchScale"), renderScale);
		hasFixedComputeGroups = hasFixedGroups != 0;
		computeGroups = QVector3D(groups[0], groups[1], groups[2]);
		computeLocalSize = QVector3D(localSize[0], localSize[1], localSize[2]);
		computeRenderScale = QVector2D(renderScale[0], renderScale[1]);
		program->release();
	}

	void Shader::LoadCode(QString vsCode, QString fsCode, BoolType useCache)
	{
		loadError.clear();
		QVector<ShaderPackRouteCandidate> routeCandidates;
		if (preserveShaderDirectives)
		{
			uniforms.clear();
			uniformNameMap.clear();
			samplerNameMap.clear();
			numUniforms = 0;
			numSamplers = 0;
			routeCandidates = ShaderPackRouting::Instrument(fsCode);
		}
		// Batching requires SSBO (GL 4.3+ only)
		if (!gl43Supported)
			useBatching = false;

		// Free program and SSBO
		deleteAndReset(program);
		if (glSsboId)
			GFX->glDeleteBuffers(1, &glSsboId);
		glSsboId = 0;

		// Convert from GLES to GLSL for a given shader
		auto processCode = [&](QString code, BoolType isVertex, BoolType isGeometryStage = false)
		{
			QString header = "";
			if (preserveShaderDirectives && isVertex && usesPackGeometry)
			{
				ShaderPackGL::PrepareGeometryVertex(code);
			}

			// GameMaker shaders rely on reordered preprocessor directives; shader packs do not.
			if (!preserveShaderDirectives)
			{
				for (QString line : code.split("\n"))
				{
					if (line.startsWith("#"))
					{
						header = line + "\n" + header;
						code.replace(line + "\n", "");
					}
				}
			}
			else
			{
				QStringList sourceLines = code.split('\n');
				QStringList remainingLines;
				IntType conditionalDepth = 0;
				for (const QString& line : sourceLines)
				{
					QString directive = line.trimmed();
					if (conditionalDepth == 0 && directive.startsWith("#version"))
						continue;
					if (directive.startsWith("#endif"))
						conditionalDepth = std::max<IntType>(0, conditionalDepth - 1);
					if (conditionalDepth == 0 && directive.startsWith("#extension"))
					{
						header += line + "\n";
						continue;
					}
					if (directive.startsWith("#if"))
						conditionalDepth++;
					remainingLines.append(line);
				}
				code = remainingLines.join('\n');
			}

			if (!isVertex && !isGeometryStage)
			{
				// Single rendertarget
				if (code.contains("gl_FragColor"))
				{
					header += "layout(location = 0) out vec4 out_FragColor;\n";
					code.replace("gl_FragColor", "out_FragColor");
					numOutputs = 1;
				}
				else // Multiple rendertargets
				{
					// Sparse and spaced legacy indices must not stop discovery at the first gap.
					QRegularExpression outputExpression("gl_FragData\\s*\\[\\s*(\\d+)\\s*\\]");
					QRegularExpressionMatchIterator outputMatches = outputExpression.globalMatch(code);
					QSet<int> declaredOutputs;
					while (outputMatches.hasNext())
					{
						QRegularExpressionMatch outputMatch = outputMatches.next();
						int outputIndex = outputMatch.captured(1).toInt();
						QString outputIndexText = QString::number(outputIndex);
						if (!declaredOutputs.contains(outputIndex))
						{
							header += "layout(location = " + outputIndexText + ") out vec4 out_FragData" + outputIndexText + ";\n";
							declaredOutputs.insert(outputIndex);
						}
						numOutputs = std::max<IntType>(numOutputs, outputIndex + 1);
					}
					code.replace(outputExpression, "out_FragData\\1");
				}
			}

			if (preserveShaderDirectives)
			{
				ShaderPackGL::PrepareLegacyCode(code);
				// Legacy pack fragment stages can use fixed-function matrices for reflection reconstruction.
				if (!isVertex && !isGeometryStage)
				{
					code.replace(QRegularExpression("\\bgl_ModelViewMatrix\\b"), "_uMatrixMV");
					code.replace(QRegularExpression("\\bgl_ProjectionMatrix\\b"), "_uMatrixP");
					code.replace(QRegularExpression("\\bgl_ModelViewProjectionMatrix\\b"), "_uMatrixMVP");
				}
				if (isVertex && code.contains(QRegularExpression("\\bgl_FrontColor\\b")))
				{
					code.replace(QRegularExpression("\\bgl_FrontColor\\b"), "miPackFrontColor");
					header += "out vec4 miPackFrontColor;\n";
				}
				if (!isVertex && !isGeometryStage && code.contains(QRegularExpression("\\bgl_Color\\b")))
				{
					code.replace(QRegularExpression("\\bgl_Color\\b"), "miPackFrontColor");
					header += "in vec4 miPackFrontColor;\n";
				}
				if (!isVertex && !isGeometryStage && usesPackGeometry)
				{
					ShaderPackGL::PrepareGeometryFragment(code);
				}
				QRegularExpression fogCoordinate("\\bgl_FogFragCoord\\b");
				if (code.contains(fogCoordinate))
				{
					code.replace(fogCoordinate, "miPackFogCoordinate");
					header += isVertex ? "out float miPackFogCoordinate;\n" : "in float miPackFogCoordinate;\n";
				}
				QRegularExpression fogColor("\\bgl_Fog\\s*\\.\\s*color\\b");
				if (code.contains(fogColor))
				{
					code.replace(fogColor, "miPackFogColor");
					header += "uniform vec4 miPackFogColor;\n";
				}
				const QMap<QString, QString> fogFields = {{"start", "miPackFogStart"}, {"end", "miPackFogEnd"},
					{"scale", "miPackFogScale"}, {"density", "miPackFogDensity"}};
				for (auto field = fogFields.constBegin(); field != fogFields.constEnd(); ++field)
				{
					QRegularExpression expression("\\bgl_Fog\\s*\\.\\s*" + field.key() + "\\b");
					if (code.contains(expression))
					{
						code.replace(expression, field.value());
						header += "uniform float " + field.value() + ";\n";
					}
				}
			}

			// Texture2D function to sample using UvRect uniform
			if (code.contains("texture2D("))
			{
				QString setLod = "";
				if (gl40Supported)
					setLod = "\tvec2 uvLod = uvRect.xy + uv * uvRect.zw;\n"
					"\tuvLod.y = 1.0 - uvLod.y;\n"
					"\tlod = textureQueryLod(s, uvLod).y;\n";
				header += "\n"
					"vec4 _sampleUvRect(sampler2D s, vec4 uvRect, bool repeat, vec2 uv)\n"
					"{\n"
					"\tfloat lod = 0.0;\n" +
					setLod +
					"\tif (repeat) uv = mod(uv, vec2(1.0, 1.0));\n"
					"\tuv = uvRect.xy + uv * uvRect.zw;\n"
					"\tuv.y = 1.0 - uv.y;\n"
					"\treturn textureLod(s, uv, lod);\n"
					"}\n\n";
			}
			if (preserveShaderDirectives && code.contains("texture2DLod("))
			{
				header += "#define texture2DLod(s, uv, lod) textureLod(s, uv, lod)\n";
			}
			if (preserveShaderDirectives && code.contains("shadow2D("))
			{
				header += "#define shadow2D(s, uv) vec4(texture(s, uv))\n";
			}
			if (preserveShaderDirectives && code.contains("shadow2DProj("))
			{
				header += "#define shadow2DProj(s, uv) vec4(textureProj(s, uv))\n";
			}
			if (preserveShaderDirectives && code.contains(QRegularExpression("\\bshadow2DLod\\s*\\(")))
			{
				header += "#define shadow2DLod(s, uv, lod) vec4(textureLod(s, uv, lod))\n";
			}

			// New keywords
			code.replace("attribute", "in");
			code.replace("varying", isVertex ? "out" : "in");
			if (preserveShaderDirectives && (isVertex || isGeometryStage))
			{
				BoolType usesPosition = code.contains("gl_Vertex") || code.contains("ftransform");
				BoolType usesTextureCoordinate = code.contains("gl_MultiTexCoord0") || code.contains("gl_TexCoord[0]");
				BoolType usesColor = code.contains("gl_Color");

				if (usesPosition && !code.contains("in_Position"))
					header += "in vec3 in_Position;\n";
				if (usesTextureCoordinate && !code.contains("in_TextureCoord"))
					header += "in vec2 in_TextureCoord;\n";
				if (usesColor && !code.contains("in_Colour"))
					header += "in vec4 in_Colour;\n";

				code.replace(QRegularExpression("\\bftransform\\s*\\(\\s*\\)"), "(_uMatrixMVP * vec4(in_Position, 1.0))");
				code.replace(QRegularExpression("\\bgl_ModelViewProjectionMatrix\\b"), "_uMatrixMVP");
				code.replace(QRegularExpression("\\bgl_ModelViewMatrix\\b"), "_uMatrixMV");
				code.replace(QRegularExpression("\\bgl_ProjectionMatrix\\b"), "_uMatrixP");
				code.replace(QRegularExpression("\\bgl_NormalMatrix\\b"), "mat3(_uMatrixMV)");
				// Mine-imator has no fixed-function texture matrix, so use identity transforms.
				code.replace(QRegularExpression("gl_TextureMatrix\\s*\\[\\s*\\d+\\s*\\]"), "mat4(1.0)");
				code.replace(QRegularExpression("\\bgl_MultiTexCoord0\\b"), "vec4(in_TextureCoord, 0.0, 1.0)");
				code.replace(QRegularExpression("\\bgl_MultiTexCoord1\\b"), "vec4(0.0, 0.0, 0.0, 1.0)");
				code.replace(QRegularExpression("gl_TexCoord\\s*\\[\\s*0\\s*\\]"), "vec4(in_TextureCoord, 0.0, 1.0)");
				code.replace(QRegularExpression("\\bgl_Vertex\\b"), "vec4(in_Position, 1.0)");
				code.replace(QRegularExpression("\\bgl_Color\\b"), "in_Colour");
			}
			if (preserveShaderDirectives)
			{
				code.replace(QRegularExpression("\\btexture2DLod\\s*\\("), "textureLod(");
				code.replace(QRegularExpression("\\btexture2DProj\\s*\\("), "textureProj(");
				code.replace(QRegularExpression("\\bshadow2D\\s*\\("), "shadow2D(");
				code.replace(QRegularExpression("\\bshadow2DProj\\s*\\("), "shadow2DProj(");
			}

			// Convert attributes (vertex)
			if (isVertex && vertexFormat == VERTEX_BUFFER)
			{
				code.replace("in vec3 in_Normal;\n", "");
				code.replace("in vec4 in_Colour;\n", "");
				code.replace("in vec4 in_Wave;\n", "");
				code.replace("in vec3 in_Tangent;\n", "");
				header += "in uint _aNormal;\n"
					"in uint _aColor;\n"
					"in uint _aData;\n"
					"in uint _aTangent;\n"
					"vec3 in_Normal = " UNPACK_VERTEX_NORMAL("_aNormal") ";\n"
					"vec4 in_Colour = " UNPACK_VERTEX_COLOR("_aColor") ";\n"
					"vec4 in_Wave = " UNPACK_VERTEX_WAVE("_aData") ";\n"
					"vec3 in_Tangent = " UNPACK_VERTEX_NORMAL("_aTangent") ";\n";
			}

			if (useBatching)
			{
				// Add index attribute & variant
				if (isVertex)
				{
					code.replace("gl_Position = ", "_vObjIndex = _objIndex;\n\tgl_Position = ");
					header += "flat out uint _vObjIndex;\nuint _objIndex = _aData >> 16;\n";
				}
				else
					header += "flat in uint _vObjIndex;\n";
			}

			// Header with nice separation
			if (header != "")
				code = header + "\n/// ----------------------------------- ///\n\n" + code;

			// Load uniforms/matrices
			LoadCodeCommon(code);

			return code;
		};

		// Process Vertex & Fragment code
		vsCode = processCode(vsCode, true);
		fsCode = processCode(fsCode, false);
		QString geometryCode;
		if (!packGeometrySource.isEmpty())
		{
			geometryCode = processCode(packGeometrySource, false, true);
		}

		// Generate SSBO buffer statement
		if (useBatching)
		{
			// Get maximum objects allowed
			batchBufferObjectSize = ceil(batchBufferObjectSize / 16.0) * 16;
			batchBufferMaxObjects = MAX_BATCH_BUFFER_SIZE / batchBufferObjectSize;
			batchBufferSize = batchBufferMaxObjects * batchBufferObjectSize;

			// Add SSBO for uniform data
			QString ssboDef = "layout(std430, binding = 2) buffer _ssbo\n{\n";
			ssboDef += "\tstruct\n\t{\n";
			for (IntType i = 0; i < numUniforms; i++)
			{
				UniformState& uni = uniforms[i];
				if (uni.isStatic)
					continue;

				ssboDef += "\t\t" + uni.typeName + " " + uni.name + ";\n";

				// Remove uniform from header and add array accesor with vertex index
				QRegularExpression uniHeader("uniform " + uni.typeName + " " + uni.name + ";(.*?)\n");
				QRegularExpression uniFind("\\b" + uni.name + "\\b");
				QString uniReplVs = "_obj[_objIndex]." + uni.name;
				QString uniReplFs = "_obj[_vObjIndex]." + uni.name;
				vsCode = vsCode.replace(uniHeader, "");
				fsCode = fsCode.replace(uniHeader, "");
				vsCode = vsCode.replace(uniFind, uniReplVs);
				fsCode = fsCode.replace(uniFind, uniReplFs);
			}

			ssboDef += "\t} _obj[" + NumStr(batchBufferMaxObjects) + "];\n};\n\n";
			vsCode = ssboDef + vsCode;
			fsCode = ssboDef + fsCode;
		}

		// Add defines
		QString defines = "#version " + glslVersion + "\n";
		defines += "#extension GL_ARB_explicit_attrib_location : enable\n";
		if (preserveShaderDirectives)
		{
			defines += ShaderPackGL::CreateMacroHeader();
		}

		// Add UvRect & TexRepeat uniform
		if (numSamplers > 0)
		{
			AddUniform("_uUvRect", "vec4", true, true, numSamplers);
			AddUniform("_uTexRepeat", "int", true, true, numSamplers);
			defines += "uniform vec4[" + NumStr(numSamplers) + "] _uUvRect;\n";
			defines += "uniform int[" + NumStr(numSamplers) + "] _uTexRepeat;\n";
		}

		// Compile
		vsCode = defines + vsCode;
		fsCode = defines + fsCode;
		if (!geometryCode.isEmpty())
		{
			geometryCode = defines + geometryCode;
		}

		program = new QOpenGLShaderProgram;
		if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, vsCode))
		{
			loadError = "Vertex compilation: " + program->log();
			loadError += ShaderPackGL::DescribeCompileErrorSource(vsCode, program->log());
			WARNING("Loading " + name + " vertex shader failed\n\t" + program->log());
			deleteAndReset(program);
			return;
		}

		if (!program->addShaderFromSourceCode(QOpenGLShader::Fragment, fsCode))
		{
			loadError = "Fragment compilation: " + program->log();
			loadError += ShaderPackGL::DescribeCompileErrorSource(fsCode, program->log());
			WARNING("Loading " + name + " fragment shader failed\n\t" + program->log());
			deleteAndReset(program);
			return;
		}

		if (!geometryCode.isEmpty() && !program->addShaderFromSourceCode(QOpenGLShader::Geometry, geometryCode))
		{
			loadError = "Geometry compilation: " + program->log();
			loadError += ShaderPackGL::DescribeCompileErrorSource(geometryCode, program->log());
			deleteAndReset(program);
			return;
		}

		// Find uniform locations
		if (program->bind())
		{
			if (preserveShaderDirectives)
			{
				QVector<ShaderPackUniform> packUniforms;
				QString reflectionError;
				if (!ShaderPackGL::ReflectUniforms(*program, packUniforms, reflectionError))
				{
					loadError = reflectionError;
					WARNING("Loading " + name + " failed: " + reflectionError);
					deleteAndReset(program);
					return;
				}
				for (const ShaderPackUniform& uniform : packUniforms)
				{
					AddUniform(uniform.name, uniform.typeName, true, uniform.arraySize > 1, uniform.arraySize);
				}
			}

			for (IntType i = 0; i < numUniforms; i++)
				if (uniforms[i].isStatic)
					uniforms[i].glLocation = program->uniformLocation(uniforms[i].name);

			for (StringType name : samplerNameMap.keys())
				samplerState[samplerNameMap[name]].glLocation = uniforms[uniformNameMap[name]].glLocation;

			for (IntType m = 0; m < 6; m++)
			{
				QString name = matrixUniformName[m];
				if (matrixState[m].active)
					matrixState[m].uniform.glLocation = uniforms[uniformNameMap[name]].glLocation;
			}
		}
		else
		{
			loadError = "Program linking: " + program->log();
			WARNING("Linking " + name + " shader failed\n\t" + program->log());
			deleteAndReset(program);
			return;
		}

		// Resolve the last active output declaration using the linked probe uniforms.
		if (preserveShaderDirectives)
		{
			for (const ShaderPackRouteCandidate& candidate : routeCandidates)
			{
				if (program->uniformLocation(candidate.uniformName) < 0)
				{
					continue;
				}
				if (!candidate.error.isEmpty())
				{
					loadError = candidate.error;
					WARNING("Loading " + name + " failed: " + candidate.error);
					deleteAndReset(program);
					return;
				}
				packOutputAttachments = candidate.attachments;
			}
			if (packOutputAttachments.isEmpty())
			{
				// Query linked outputs as well as legacy indices, so modern layout outputs work.
				QRegularExpression outputDeclaration("\\bout\\s+\\w+\\s+(\\w+)\\s*;");
				QRegularExpressionMatchIterator declarations = outputDeclaration.globalMatch(fsCode);
				IntType linkedOutputCount = 1;
				while (declarations.hasNext())
				{
					QString outputName = declarations.next().captured(1);
					QByteArray outputNameUtf8 = outputName.toUtf8();
					GLint outputLocation = GFX->glGetFragDataLocation(program->programId(), outputNameUtf8.constData());
					linkedOutputCount = std::max<IntType>(linkedOutputCount, outputLocation + 1);
				}
				for (IntType outputIndex = 0; outputIndex < linkedOutputCount; outputIndex++)
				{
					packOutputAttachments.append(static_cast<int>(outputIndex));
				}
			}
		}

		// Store attribute locations
		switch (vertexFormat)
		{
			case PRIMITIVE:
				attributeLocation[0] = program->attributeLocation("in_Position");
				attributeLocation[1] = program->attributeLocation("in_Colour");
				attributeLocation[2] = program->attributeLocation("in_TextureCoord");
				break;

			case VERTEX_BUFFER:
				attributeLocation[0] = program->attributeLocation("in_Position");
				attributeLocation[1] = program->attributeLocation("_aNormal");
				attributeLocation[2] = program->attributeLocation("_aColor");
				attributeLocation[3] = program->attributeLocation("in_TextureCoord");
				attributeLocation[4] = program->attributeLocation("_aData");
				attributeLocation[5] = program->attributeLocation("_aTangent");
				break;

			case WORLD:
				attributeLocation[0] = program->attributeLocation("in_Pos");
				attributeLocation[1] = program->attributeLocation("in_Data");
				break;

			default:
				WARNING("Unknown vertex format");
		}

		// Create buffers for batching
		if (useBatching)
		{
			// Create batch buffer
			batchBufferData = new char[batchBufferSize];

			// Create SSBO and initialize
			GFX->glGenBuffers(1, &glSsboId);
			GFX->glBindBuffer(GL_SHADER_STORAGE_BUFFER, glSsboId);
			GFX->glBufferData(GL_SHADER_STORAGE_BUFFER, batchBufferSize, batchBufferData, GL_DYNAMIC_COPY);
			GFX->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
			GL_CHECK_ERROR();

			// Get block index
			glSsboBlockIndex = gl43Core->glGetProgramResourceIndex(program->programId(), GL_SHADER_STORAGE_BLOCK, "_ssbo");
		}

		program->release();
	}
}
#endif
