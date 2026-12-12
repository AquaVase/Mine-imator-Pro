#include "ShaderPackRenderer.hpp"
#include <QScopeGuard>
#include "Asset/VertexBuffer.hpp"

#include "AppHandler.hpp"
#include "Asset\Shader.hpp"
#include "Asset\Surface.hpp"
#include "Asset/Sprite.hpp"
#include "Render/TexturePage.hpp"
#include "Render/Texture.hpp"
#include "Generated\GmlFunc.hpp"
#include "Render\GraphicsApiHandler.hpp"
#include "Render\PrimitiveRenderer.hpp"
#include "Render/Mesh.hpp"
#include "ShaderPack.hpp"
#include "ShaderPackRouting.hpp"
#include "ShaderPackProperties.hpp"
#include "ShaderPackGL.hpp"
#include "Type/MatrixType.hpp"
#include <cmath>
#include <array>
#include <limits>
#if API_OPENGL
#include <QOpenGLExtraFunctions>
#endif
#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
#include <QTemporaryDir>
#define ZIP_STATIC
#include <zip.h>
#endif

namespace
{
	// Converts Qt's column/row matrix view to the engine's column-major matrix without transposition.
	CppProject::Matrix ToEngineMatrix(const QMatrix4x4& matrix)
	{
		CppProject::Matrix result;
		for (int columnIndex = 0; columnIndex < 4; columnIndex++)
		{
			for (int rowIndex = 0; rowIndex < 4; rowIndex++)
			{
				result.m[columnIndex * 4 + rowIndex] = matrix(rowIndex, columnIndex);
			}
		}
		return result;
	}
}

namespace CppProject
{
#if API_OPENGL
	ShaderPackRenderer::ColorTarget::~ColorTarget()
	{
		if (geometryDepthTexture)
		{
			GFX->glDeleteTextures(1, &geometryDepthTexture);
		}
		if (shadowDepthTexture)
		{
			GFX->glDeleteTextures(1, &shadowDepthTexture);
		}
		if (waterDepthTexture)
		{
			GFX->glDeleteTextures(1, &waterDepthTexture);
		}
		for (Surface* surface : shadowColors)
		{
			delete surface;
		}
		for (const QVector<Surface*>& bank : banks)
		{
			for (Surface* surface : bank)
			{
				delete surface;
			}
		}
	}
#endif

	ShaderPackRenderer& ShaderPackRenderer::Instance()
	{
		static ShaderPackRenderer renderer;
		return renderer;
	}

	ShaderPackRenderer::ShaderPackRenderer()
	{
	}

	ShaderPackRenderer::~ShaderPackRenderer()
	{
		Close();
	}

	BoolType ShaderPackRenderer::Open(const QString& archivePath, QString& error)
	{
		Close();
		lastSkippedPrograms.clear();
		lastRenderError.clear();

		ShaderPackSource source;
		if (!source.Open(archivePath, error))
		{
			return false;
		}

#if API_OPENGL
		QOpenGLContext* context = QOpenGLContext::currentContext();
		GLint previousProgram = 0;
		GFX->glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
		// Linking pack stages temporarily binds their programs. Restore the editor's live program on every exit.
		auto restoreProgram = qScopeGuard([previousProgram]
		{
			GFX->glUseProgram(static_cast<GLuint>(previousProgram));
		});
		QSurfaceFormat format = context->format();
		bool hasSamplerObjects = format.majorVersion() > 3 || (format.majorVersion() == 3 && format.minorVersion() >= 3) ||
			context->hasExtension("GL_ARB_sampler_objects");
		if (!hasSamplerObjects)
		{
			error = "Shader-pack rendering requires OpenGL sampler objects (OpenGL 3.3 or GL_ARB_sampler_objects).";
			return false;
		}
		ShaderPackProperties properties;
		QHash<QString, QByteArray> optionSources;
		if (!source.ReadOptionSources(optionSources, error))
		{
			return false;
		}
		QString optionDefaults = ShaderPackGL::BuildOptionDefaults(optionSources);
		for (const QByteArray& optionSource : optionSources)
		{
			// BSL's default slope bias grows with eye distance, detaching shadows as an editor camera zooms out.
			// Select its existing normal-offset option; that mode depends on the stable shadow projection instead.
			bool hasBslReceiver = optionSource.contains("vec3 GetShadow(vec3 worldPos, vec3 normal, float NoL");
			bool hasDistanceBias = optionSource.contains("float distanceBias = sqrt(dot(worldPos.xyz, worldPos.xyz)) * 0.005;");
			if (hasBslReceiver && hasDistanceBias && optionDefaults.contains("#define SHADOW_BIAS "))
			{
				usesNormalOffsetShadowBias = true;
				ShaderPackGL::OverrideOptionValue(optionDefaults, "SHADOW_BIAS", "1");
				break;
			}
		}
		// Expands one stage and applies exactly the same selected options used by property preprocessing.
		auto expandStage = [&](const QString& path, QByteArray& expanded)
		{
			if (!source.ExpandIncludes(path, expanded, error))
			{
				return false;
			}
			if (usesNormalOffsetShadowBias)
			{
				QString code = QString::fromUtf8(expanded);
				ShaderPackGL::OverrideOptionValue(code, "SHADOW_BIAS", "1");
				expanded = code.toUtf8();
			}
			QString projectionSource = QString::fromUtf8(expanded);
			if (ShaderPackGL::PrepareFiniteProjection(projectionSource))
			{
				hasFiniteProjectionGuard = true;
				expanded = projectionSource.toUtf8();
			}
			bool hasArchiveNoise = properties.GetProperties("texture.").contains("texture.noise");
			if (!hasArchiveNoise && expanded.contains("noiseTextureResolution") &&
				!ShaderPackGL::ReadNoiseResolution(QString::fromUtf8(expanded), noiseResolution, error, Shader::glslVersion))
			{
				return false;
			}
			return true;
		};
		QByteArray rawProperties;
		QByteArray filteredProperties;
		if (!source.ReadSource("shaders.properties", rawProperties, error) ||
			!ShaderPackGL::PreprocessProperties(rawProperties, optionDefaults, filteredProperties, error, Shader::glslVersion) ||
			!properties.Parse(filteredProperties, error) || !customUniforms.Load(properties, error) ||
			!properties.GetBufferSizes(colorSizes, error))
		{
			return false;
		}
		QString conditionWorld;
		if (!ShaderPackGL::ReadNativeCloudVisibility(properties.GetProperties(""), optionDefaults,
			hasNativeClouds, error, Shader::glslVersion))
		{
			Close();
			return false;
		}
		if (source.GetWorlds().contains("world0"))
		{
			conditionWorld = "world0";
		}
		QStringList orderedProgramNames;
		orderedProgramNames.append("deferred");
		for (IntType deferredIndex = 1; deferredIndex < 100; deferredIndex++)
		{
			orderedProgramNames.append("deferred" + NumStr(deferredIndex));
		}
		orderedProgramNames.append("composite");
		for (IntType compositeIndex = 1; compositeIndex < 100; compositeIndex++)
		{
			orderedProgramNames.append("composite" + NumStr(compositeIndex));
		}
		orderedProgramNames.append("final");
		QStringList flipProgramNames = orderedProgramNames;
		flipProgramNames.append("composite_pre");
		flipProgramNames.append("deferred_pre");
		for (const QString& programName : flipProgramNames)
		{
			QHash<int, bool> flips;
			if (!properties.GetBufferFlips(programName, flips, error))
			{
				Close();
				return false;
			}
			bufferFlips.insert("shaderpack_" + programName, flips);
		}

		// A base stage may own compute work and a separate graphics program in OptiFine's execution order.
		struct SelectedPass
		{
			const ShaderPackProgram* program;
			bool isCompute;
		};
		QVector<SelectedPass> selectedPrograms;
		for (const QString& programName : orderedProgramNames)
		{
			for (int suffixIndex = 0; suffixIndex <= 26; suffixIndex++)
			{
				QString computeName = programName;
				if (suffixIndex > 0)
				{
					computeName += "_" + QString(QChar('a' + suffixIndex - 1));
				}
				const ShaderPackProgram* compute = source.FindProgram(computeName, "world0");
				if (compute && !compute->computePath.isEmpty())
				{
					selectedPrograms.append({compute, true});
				}
			}
			const ShaderPackProgram* selectedProgram = source.FindProgram(programName, "world0");
			if (selectedProgram && selectedProgram->HasGraphicsStages())
			{
				selectedPrograms.append({selectedProgram, false});
			}
		}

		if (selectedPrograms.isEmpty())
		{
			error = "The shader pack does not contain a supported composite or final stage.";
			return false;
		}
		const ShaderPackProgram* geometryProgram = nullptr;
		// OptiFine falls back through textured lighting, textured, and basic when terrain is absent.
		const QStringList geometryFallbacks = {"gbuffers_terrain", "gbuffers_textured_lit", "gbuffers_textured", "gbuffers_basic"};
		for (const QString& programName : geometryFallbacks)
		{
			const ShaderPackProgram* candidate = source.FindProgram(programName, "world0");
			if (candidate && candidate->HasGraphicsStages())
			{
				geometryProgram = candidate;
				break;
			}
		}
		if (geometryProgram && geometryProgram->HasGraphicsStages())
		{
			QByteArray vertexSource;
			QByteArray fragmentSource;
			QByteArray geometrySource;
			if (!expandStage(geometryProgram->vertexPath, vertexSource) ||
				!expandStage(geometryProgram->fragmentPath, fragmentSource) ||
				(!geometryProgram->geometryPath.isEmpty() && !expandStage(geometryProgram->geometryPath, geometrySource)))
			{
				Close();
				return false;
			}
			QString alphaExpression;
			float alphaTestReference = 0.0f;
			QString adaptedFragment = QString::fromUtf8(fragmentSource);
			if (!properties.GetAlphaTest(geometryProgram->name, alphaExpression, error) ||
				!properties.GetAlphaTestReference(geometryProgram->name, alphaTestReference, error) ||
				!ShaderPackGL::PrepareAlphaTest(adaptedFragment, alphaExpression, error))
			{
				Close();
				return false;
			}
			geometryShader = new Shader("shaderpack_" + geometryProgram->name, Shader::VERTEX_BUFFER, false, false);
			geometryShader->LoadPackCode(QString::fromUtf8(vertexSource), adaptedFragment, true, QString::fromUtf8(geometrySource));
			if (!geometryShader->IsLoaded())
			{
				error = "The shader pack " + geometryProgram->name + " stage failed: " + geometryShader->loadError;
				Close();
				return false;
			}
			alphaTestReferences.insert(geometryShader, alphaTestReference);
			ShaderPackGL::ColorMetadata metadata;
			if (!ShaderPackGL::ReadColorMetadata(QString::fromUtf8(fragmentSource), metadata, error, Shader::glslVersion))
			{
				Close();
				return false;
			}
			colorFormats = metadata.formats;
			colorClearEnabled = metadata.clearEnabled;
			colorClearColors = metadata.clearColors;
			stageMipmapFlags.insert(geometryShader, metadata.mipmapEnabled);
		}

		const ShaderPackProgram* skyProgram = source.FindProgram("gbuffers_skybasic", "world0");
		if (skyProgram && skyProgram->HasGraphicsStages())
		{
			QByteArray vertexSource;
			QByteArray fragmentSource;
			QByteArray geometrySource;
			if (!expandStage(skyProgram->vertexPath, vertexSource) ||
				!expandStage(skyProgram->fragmentPath, fragmentSource) ||
				(!skyProgram->geometryPath.isEmpty() && !expandStage(skyProgram->geometryPath, geometrySource)))
			{
				Close();
				return false;
			}
			skyShader = new Shader("shaderpack_gbuffers_skybasic", Shader::VERTEX_BUFFER, false, false);
			skyShader->LoadPackCode(QString::fromUtf8(vertexSource), QString::fromUtf8(fragmentSource), true, QString::fromUtf8(geometrySource));
			if (!skyShader->IsLoaded())
			{
				error = "The shader pack sky stage failed: " + skyShader->loadError;
				Close();
				return false;
			}
			ShaderPackGL::ColorMetadata metadata;
			if (!ShaderPackGL::ReadColorMetadata(QString::fromUtf8(fragmentSource), metadata, error, Shader::glslVersion))
			{
				Close();
				return false;
			}
			for (auto format = metadata.formats.constBegin(); format != metadata.formats.constEnd(); ++format)
			{
				colorFormats.insert(format.key(), format.value());
			}
			for (auto clear = metadata.clearEnabled.constBegin(); clear != metadata.clearEnabled.constEnd(); ++clear)
			{
				colorClearEnabled.insert(clear.key(), clear.value());
			}
			for (auto color = metadata.clearColors.constBegin(); color != metadata.clearColors.constEnd(); ++color)
			{
				colorClearColors.insert(color.key(), color.value());
			}
			stageMipmapFlags.insert(skyShader, metadata.mipmapEnabled);
		}
		const ShaderPackProgram* waterProgram = source.FindProgram("gbuffers_water", "world0");
		if (waterProgram && waterProgram->HasGraphicsStages())
		{
			QByteArray vertexSource;
			QByteArray fragmentSource;
			QByteArray geometrySource;
			QString alphaExpression;
			float alphaTestReference = 0.0f;
			if (!expandStage(waterProgram->vertexPath, vertexSource) ||
				!expandStage(waterProgram->fragmentPath, fragmentSource) ||
				(!waterProgram->geometryPath.isEmpty() && !expandStage(waterProgram->geometryPath, geometrySource)) ||
				!properties.GetAlphaTest("gbuffers_water", alphaExpression, error) ||
				!properties.GetAlphaTestReference("gbuffers_water", alphaTestReference, error))
			{
				Close();
				return false;
			}
			QString adaptedFragment = QString::fromUtf8(fragmentSource);
			if (!ShaderPackGL::PrepareAlphaTest(adaptedFragment, alphaExpression, error))
			{
				Close();
				return false;
			}
			waterShader = new Shader("shaderpack_gbuffers_water", Shader::VERTEX_BUFFER, false, false);
			waterShader->LoadPackCode(QString::fromUtf8(vertexSource), adaptedFragment, true, QString::fromUtf8(geometrySource));
			if (!waterShader->IsLoaded())
			{
				error = "The shader pack water stage failed: " + waterShader->loadError;
				Close();
				return false;
			}
			alphaTestReferences.insert(waterShader, alphaTestReference);
			ShaderPackGL::ColorMetadata metadata;
			if (!ShaderPackGL::ReadColorMetadata(QString::fromUtf8(fragmentSource), metadata, error, Shader::glslVersion))
			{
				Close();
				return false;
			}
			for (auto format = metadata.formats.constBegin(); format != metadata.formats.constEnd(); ++format)
			{
				colorFormats.insert(format.key(), format.value());
			}
			for (auto clear = metadata.clearEnabled.constBegin(); clear != metadata.clearEnabled.constEnd(); ++clear)
			{
				colorClearEnabled.insert(clear.key(), clear.value());
			}
			for (auto clearColor = metadata.clearColors.constBegin(); clearColor != metadata.clearColors.constEnd(); ++clearColor)
			{
				colorClearColors.insert(clearColor.key(), clearColor.value());
			}
			stageMipmapFlags.insert(waterShader, metadata.mipmapEnabled);
		}
		QByteArray blockPropertiesSource;
		QByteArray filteredBlockProperties;
		ShaderPackProperties blockProperties;
		if ((source.ContainsSource("block.properties") && !source.ReadSource("block.properties", blockPropertiesSource, error)) ||
			!ShaderPackGL::PreprocessProperties(blockPropertiesSource, optionDefaults, filteredBlockProperties, error, Shader::glslVersion, true) ||
			!blockProperties.Parse(filteredBlockProperties, error))
		{
			Close();
			return false;
		}
		QHash<QString, QString> blockMappings = blockProperties.GetProperties("block.");
		if (!source.ContainsSource("block.properties"))
		{
			// Older packs without remapping use Minecraft's legacy numeric flowing-water ID.
			waterBlockId = 8;
		}
		QStringList blockKeys = blockMappings.keys();
		blockKeys.sort();
		for (const QString& blockKey : blockKeys)
		{
			QStringList blocks = blockMappings.value(blockKey).split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
			if (blocks.contains("minecraft:water") || blocks.contains("water"))
			{
				bool hasBlockId = false;
				int candidateId = blockKey.mid(6).toInt(&hasBlockId);
				if (hasBlockId)
				{
					waterBlockId = candidateId;
				}
			}
		}
		const ShaderPackProgram* shadowProgram = source.FindProgram("shadow", "world0");
		if (shadowProgram && shadowProgram->HasGraphicsStages())
		{
			QByteArray vertexSource;
			QByteArray fragmentSource;
			QByteArray geometrySource;
			QString alphaExpression;
			float alphaTestReference = 0.0f;
			if (!expandStage(shadowProgram->vertexPath, vertexSource) ||
				!expandStage(shadowProgram->fragmentPath, fragmentSource) ||
				!properties.GetAlphaTest("shadow", alphaExpression, error) ||
				!properties.GetAlphaTestReference("shadow", alphaTestReference, error))
			{
				Close();
				return false;
			}
			if (!shadowProgram->geometryPath.isEmpty() && !expandStage(shadowProgram->geometryPath, geometrySource))
			{
				Close();
				return false;
			}
			QString adaptedFragment = QString::fromUtf8(fragmentSource);
			if (!ShaderPackGL::PrepareAlphaTest(adaptedFragment, alphaExpression, error) ||
				!ShaderPackGL::ReadShadowSettings(QString::fromUtf8(fragmentSource), shadowResolution, shadowDistance, error, Shader::glslVersion, &packSunPathRotation))
			{
				Close();
				return false;
			}
			QString shadowMetadataSource = QString::fromUtf8(fragmentSource);
			// Keep regular scene attachment declarations distinct while querying shadowcolor format metadata.
			QRegularExpression sceneMetadata("\\b(colortex[0-9]+|gcolor|gdepth|gnormal|composite|gaux[1-4])(Format|ClearColor|Clear|MipmapEnabled)\\b");
			shadowMetadataSource.replace(sceneMetadata, "miPackSceneMetadata\\1\\2");
			shadowMetadataSource.replace(QRegularExpression("\\bshadowcolor([0-9]+)(Format|ClearColor|Clear|MipmapEnabled)\\b"), "colortex\\1\\2");
			ShaderPackGL::ColorMetadata shadowMetadata;
			if (!ShaderPackGL::ReadColorMetadata(shadowMetadataSource, shadowMetadata, error, Shader::glslVersion))
			{
				Close();
				return false;
			}
			shadowColorFormats = shadowMetadata.formats;
			shadowShader = new Shader("shaderpack_shadow", Shader::VERTEX_BUFFER, false, false);
			shadowShader->LoadPackCode(QString::fromUtf8(vertexSource), adaptedFragment, true, QString::fromUtf8(geometrySource));
			if (!shadowShader->IsLoaded())
			{
				error = "The shader pack shadow stage failed: " + shadowShader->loadError;
				Close();
				return false;
			}
			alphaTestReferences.insert(shadowShader, alphaTestReference);
			QOpenGLContext::currentContext()->extraFunctions()->glGenSamplers(1, &shadowComparisonSampler);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			QOpenGLContext::currentContext()->extraFunctions()->glSamplerParameteri(shadowComparisonSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}

		for (const SelectedPass& pass : selectedPrograms)
		{
			const ShaderPackProgram* program = pass.program;
			QByteArray vertexSource;
			QByteArray fragmentSource;
			QByteArray geometrySource;
			bool hasSource = pass.isCompute ? expandStage(program->computePath, fragmentSource) :
				expandStage(program->vertexPath, vertexSource) && expandStage(program->fragmentPath, fragmentSource);
			if (!hasSource)
			{
				Close();
				return false;
			}
			QString condition;
			if (properties.FindProgramCondition(program->name, conditionWorld, condition))
			{
				bool isEnabled = false;
				if (!ShaderPackGL::EvaluateProgramCondition(condition, optionDefaults,
					isEnabled, error, Shader::glslVersion))
				{
					error = "Program condition for " + program->name + ": " + error;
					Close();
					return false;
				}
				if (!isEnabled)
				{
					QString programPath = conditionWorld.isEmpty() ? program->name : conditionWorld + "/" + program->name;
					lastSkippedPrograms.append(programPath);
					continue;
				}
			}
			if (!pass.isCompute && !program->geometryPath.isEmpty() &&
				!expandStage(program->geometryPath, geometrySource))
			{
				Close();
				return false;
			}

			ShaderPackGL::ColorMetadata metadata;
			if (!ShaderPackGL::ReadColorMetadata(QString::fromUtf8(fragmentSource), metadata, error, Shader::glslVersion))
			{
				error = "Color formats for " + program->name + ": " + error;
				Close();
				return false;
			}
			for (auto format = metadata.formats.constBegin(); format != metadata.formats.constEnd(); ++format)
			{
				colorFormats.insert(format.key(), format.value());
			}
			for (auto clear = metadata.clearEnabled.constBegin(); clear != metadata.clearEnabled.constEnd(); ++clear)
			{
				colorClearEnabled.insert(clear.key(), clear.value());
			}
			for (auto clearColor = metadata.clearColors.constBegin(); clearColor != metadata.clearColors.constEnd(); ++clearColor)
			{
				colorClearColors.insert(clearColor.key(), clearColor.value());
			}

			Shader* shader = new Shader("shaderpack_" + program->name, Shader::PRIMITIVE, false, false);
			if (pass.isCompute)
			{
				shader->LoadComputeCode(QString::fromUtf8(fragmentSource));
			}
			else
			{
				shader->LoadPackCode(QString::fromUtf8(vertexSource), QString::fromUtf8(fragmentSource), false,
					QString::fromUtf8(geometrySource));
			}
			if (!shader->IsLoaded())
			{
				QString shaderError = shader->loadError;
				delete shader;
				Close();
				error = "The shader pack " + program->name +
					" stage failed: " + shaderError;
				return false;
			}

			GLint maxDrawBuffers = 0;
			GFX->glGetIntegerv(GL_MAX_DRAW_BUFFERS, &maxDrawBuffers);
			if (shader->packOutputAttachments.size() > maxDrawBuffers)
			{
				delete shader;
				Close();
				error = "The shader pack " + program->name + " requires more draw buffers than this GPU supports.";
				return false;
			}
			postShaders.append(shader);
			stageMipmapFlags.insert(shader, metadata.mipmapEnabled);
			if (program->name == "final" && !pass.isCompute)
			{
				finalShader = shader;
			}
		}

		if (postShaders.isEmpty())
		{
			error = "The shader pack configuration disables every supported post-processing program.";
			Close();
			return false;
		}
		if (!LoadCustomTextures(source, properties, error))
		{
			Close();
			return false;
		}

		displaySurface = new Surface({}, false, true);
		clearSurface = new Surface({}, false, true);

		// Neutral depth inputs keep sampler types valid until scene depth/shadow passes exist.
		// These one-valued textures are placeholders, not scene or comparison-shadow results.
		GLint previousTexture = 0;
		GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		for (bool isShadowComparison : {false, true})
		{
			GLuint textureId = 0;
			GFX->glGenTextures(1, &textureId);
			GFX->glBindTexture(GL_TEXTURE_2D, textureId);
			float clearDepth = 1.0f;
			GFX->glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 1, 1, 0,
				GL_DEPTH_COMPONENT, GL_FLOAT, &clearDepth);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
			GLint comparisonMode = isShadowComparison ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE;
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, comparisonMode);
			if (isShadowComparison)
			{
				shadowFallbackTexture = textureId;
			}
			else
			{
				depthFallbackTexture = textureId;
			}
		}
		for (bool isNormal : {false, true})
		{
			GLuint textureId = 0;
			GFX->glGenTextures(1, &textureId);
			GFX->glBindTexture(GL_TEXTURE_2D, textureId);
			GLfloat color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
			if (isNormal)
			{
				color[0] = 0.5f;
				color[1] = 0.5f;
			}
			GFX->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, color);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			if (isNormal)
			{
				normalFallbackTexture = textureId;
			}
			else
			{
				albedoFallbackTexture = textureId;
			}
		}
		GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);

		this->archivePath = archivePath;
		return true;
#else
		error = "Shader packs require the OpenGL renderer on Windows.";
		return false;
#endif
	}

	void ShaderPackRenderer::Close()
	{
#if API_OPENGL
		if ((!postShaders.isEmpty() || shadowShader || waterShader) && QOpenGLContext::currentContext())
		{
			// Finish queued pack draws before releasing retained buffers, samplers, and stage-owned textures on a switch.
			GFX->SubmitBatch();
			GFX->glFinish();
		}
#endif
#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
		diagnosticObserver = {};
#endif
		currentScene = nullptr;
		isCapturingGeometry = false;
		hasNativeClouds = true;
#if API_OPENGL
		boundGeometryVertices = nullptr;
		boundGeometryIndices = nullptr;
		boundGeometryBounds = nullptr;
#endif
		customUniforms = ShaderPackUniforms();
		customUniformValues.clear();
		unavailableCustomUniforms.clear();
		sceneInputs.Clear();
		hasReportedSceneError = false;
		for (Shader* shader : postShaders)
		{
			delete shader;
		}
		postShaders.clear();
		delete geometryShader;
		geometryShader = nullptr;
		delete waterShader;
		waterShader = nullptr;
		delete skyShader;
		skyShader = nullptr;
		skyGeometry.clear();
		waterBlockId = -1;
		isCapturingWater = false;
		usesNormalOffsetShadowBias = false;
		noiseResolution = 256;
		hasGeneratedNoise = false;
		hasFiniteProjectionGuard = false;
		delete shadowShader;
		shadowShader = nullptr;
#if API_OPENGL
		activeShadowTarget = nullptr;
		if (shadowComparisonSampler)
		{
			QOpenGLContext::currentContext()->extraFunctions()->glDeleteSamplers(1, &shadowComparisonSampler);
			shadowComparisonSampler = 0;
		}
		colorTargets.clear();
		colorFormats.clear();
		colorSizes.clear();
		shadowColorFormats.clear();
		colorClearEnabled.clear();
		colorClearColors.clear();
		stageMipmapFlags.clear();
		alphaTestReferences.clear();
		generatedMipmapTextures.clear();
		customTextures.clear();
		nativeResourceBindings.clear();
		bufferFlips.clear();
		replacedCustomAttachments.clear();
		unavailableCustomResources.clear();
#endif
		delete displaySurface;
		displaySurface = nullptr;
		delete clearSurface;
		clearSurface = nullptr;
#if API_OPENGL
		for (IntType textureId : {depthFallbackTexture, shadowFallbackTexture, albedoFallbackTexture, normalFallbackTexture})
		{
			if (textureId != 0)
			{
				GLuint glTextureId = static_cast<GLuint>(textureId);
				GFX->glDeleteTextures(1, &glTextureId);
			}
		}
#endif
		depthFallbackTexture = 0;
		shadowFallbackTexture = 0;
		albedoFallbackTexture = 0;
		normalFallbackTexture = 0;
		activeGeometryDepthTexture = 0;
		activeWaterDepthTexture = 0;
		finalShader = nullptr;
		archivePath.clear();
	}

	BoolType ShaderPackRenderer::IsReady() const
	{
		return !postShaders.isEmpty() && postShaders.last()->IsLoaded();
	}

	BoolType ShaderPackRenderer::HasNativeClouds() const
	{
		return !IsReady() || hasNativeClouds;
	}

	QString ShaderPackRenderer::GetArchivePath() const
	{
		return archivePath;
	}

	QString ShaderPackRenderer::GetLastRenderError() const
	{
		return lastRenderError;
	}

	QStringList ShaderPackRenderer::GetLoadedCustomTextures() const
	{
#if API_OPENGL
		QStringList keys = customTextures.keys();
		keys.sort();
		return keys;
#else
		return {};
#endif
	}

	QStringList ShaderPackRenderer::GetUnavailableCustomResources() const
	{
#if API_OPENGL
		return unavailableCustomResources;
#else
		return {};
#endif
	}

	QStringList ShaderPackRenderer::GetUnavailableCustomUniforms() const
	{
		return unavailableCustomUniforms;
	}

	QStringList ShaderPackRenderer::GetEvaluatedCustomUniforms() const
	{
		QStringList names = customUniformValues.keys();
		names.sort();
		return names;
	}

	IntType ShaderPackRenderer::GetCapturedGeometryDrawCount() const
	{
		return currentScene ? currentScene->geometry.size() : 0;
	}

	IntType ShaderPackRenderer::GetRenderedGeometryDrawCount() const
	{
		return renderedGeometryDrawCount;
	}

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS) && API_OPENGL
	bool ShaderPackRenderer::CheckEmptySkyDepth(QString& error)
	{
		if (!currentScene || !currentScene->geometry.isEmpty() || !activeGeometryDepthTexture)
		{
			error = "The empty-sky check requires a captured scene without native meshes and a rendered sky depth target.";
			return false;
		}
		QSize size = currentScene->captureSize;
		QVector<float> depth(size.width() * size.height());
		GLint previousTexture = 0;
		GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		GFX->glBindTexture(GL_TEXTURE_2D, activeGeometryDepthTexture);
		GFX->glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
		GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);
		for (float sample : depth)
		{
			if (sample != 1.0f)
			{
				error = "Sky geometry wrote scene depth; pack post programs would interpret it as terrain.";
				return false;
			}
		}
		return true;
	}

	bool ShaderPackRenderer::CheckWaterBuffers(QString& error, int& waterPixels, bool requiresVisibleWater)
	{
		waterPixels = 0;
		if (!waterShader || (currentScene && currentScene->geometry.isEmpty()))
		{
			return true;
		}
		if (!currentScene || !activeWaterDepthTexture || !activeGeometryDepthTexture || activeWaterDepthTexture == activeGeometryDepthTexture)
		{
			error = "Visible water did not produce separate opaque and translucent depth layers.";
			return false;
		}
		QSize size = currentScene->captureSize;
		QVector<float> opaqueDepth(size.width() * size.height());
		QVector<float> waterDepth(opaqueDepth.size());
		GLint previousTexture = 0;
		GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		GFX->glBindTexture(GL_TEXTURE_2D, activeGeometryDepthTexture);
		GFX->glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, opaqueDepth.data());
		GFX->glBindTexture(GL_TEXTURE_2D, activeWaterDepthTexture);
		GFX->glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, waterDepth.data());
		GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);
		for (int pixelIndex = 0; pixelIndex < opaqueDepth.size(); pixelIndex++)
		{
			float opaque = opaqueDepth[pixelIndex];
			float water = waterDepth[pixelIndex];
			if (!std::isfinite(opaque) || !std::isfinite(water) || water < 0.0f || water > opaque + 0.000001f)
			{
				error = "Water depth contains invalid samples or lost the preserved opaque depth.";
				return false;
			}
			if (water < opaque - 0.000001f && opaque < 1.0f)
			{
				waterPixels++;
			}
		}
		if (requiresVisibleWater && waterPixels == 0)
		{
			error = "The diagnostic water plane did not write depth above the opaque scene.";
			return false;
		}
		return true;
	}

	bool ShaderPackRenderer::CheckShadowCameraPlacement(QString& error)
	{
		if (!currentScene || !shadowShader || currentScene->geometry.isEmpty())
		{
			return true;
		}
		QVector3D originalPosition = currentScene->camera.position;
		QMatrix4x4 originalView = shadowModelView;
		QMatrix4x4 originalProjection = shadowProjection;
		QMatrix4x4 originalCasterView = shadowCasterModelView;
		QVector3D originalOrigin = shadowOrigin;
		QVector3D knownScenePoint = shadowOrigin;
		QVector4D originalClip = shadowProjection * shadowModelView * QVector4D(knownScenePoint - originalPosition, 1.0f);
		currentScene->camera.position += QVector3D(600.0f, 800.0f, -900.0f);
		UpdateShadowMatrices();
		QVector4D movedClip = shadowProjection * shadowModelView * QVector4D(knownScenePoint - currentScene->camera.position, 1.0f);
		currentScene->camera.position = originalPosition;
		shadowModelView = originalView;
		shadowProjection = originalProjection;
		shadowCasterModelView = originalCasterView;
		shadowOrigin = originalOrigin;
		if ((originalClip - movedClip).length() > 0.0001f || std::abs(movedClip.x()) > 1.0f ||
			std::abs(movedClip.y()) > 1.0f || std::abs(movedClip.z()) > 1.0f)
		{
			error = "Moving the editor camera displaced or clipped the same scene point in the shadow projection.";
			return false;
		}
		return true;
	}

	bool ShaderPackRenderer::CheckShadowReceiverStability(QString& error, bool& wasChecked, float& maximumDifference,
		float& contactShadow, bool requiresFixtureContact)
	{
		wasChecked = false;
		maximumDifference = 0.0f;
		contactShadow = 1.0f;
		if (!currentScene || currentScene->geometry.isEmpty() || !activeShadowTarget)
		{
			return true;
		}
		ShaderPackSource source;
		if (!source.Open(archivePath, error))
		{
			return false;
		}
		const ShaderPackProgram* terrain = source.FindProgram("gbuffers_terrain", "world0");
		if (!terrain)
		{
			return true;
		}
		QByteArray expandedFragment;
		if (!source.ExpandIncludes(terrain->fragmentPath, expandedFragment, error))
		{
			return false;
		}
		QString fragment = QString::fromUtf8(expandedFragment);
		// This probe calls BSL's own receiver implementation, including its distortion, bias, and filtering.
		if (!fragment.contains("vec3 GetShadow(vec3 worldPos, vec3 normal, float NoL") || !fragment.contains("float shadowMapBias"))
		{
			return true;
		}
		wasChecked = true;
		if (usesNormalOffsetShadowBias)
		{
			ShaderPackGL::OverrideOptionValue(fragment, "SHADOW_BIAS", "1");
		}
		fragment.replace(QRegularExpression("\\bvoid\\s+main\\s*\\(\\s*(?:void\\s*)?\\)"), "void miUnusedTerrainMain()");
		fragment += "\nuniform vec3 miProbeOrigin;\nuniform float miProbeNoL;\n"
			"// Evaluates the pack receiver at a fixed world grid independently of the editor camera raster.\n"
			"void main()\n{\n"
			"    vec3 worldPoint = miProbeOrigin + vec3(gl_FragCoord.x / 16.0, 0.0, gl_FragCoord.y / 16.0);\n"
			"    vec3 viewNormal = mat3(gbufferModelView) * vec3(0.0, 1.0, 0.0);\n"
			"    vec3 shadow = GetShadow(worldPoint - cameraPosition, viewNormal, miProbeNoL, 0.0, 1.0);\n"
			"    gl_FragData[0] = vec4(shadow, 1.0);\n}\n/* DRAWBUFFERS:0 */\n";
		QString vertex = "#version 330 compatibility\n"
			"// Covers a fixed receiver sampling grid with the production normalized post quad.\n"
			"void main()\n{\n    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
		Shader probe("shaderpack_bsl_shadow_receiver_probe", Shader::PRIMITIVE, false, false);
		probe.LoadPackCode(vertex, fragment);
		if (!probe.IsLoaded())
		{
			error = "BSL receiver probe compilation failed: " + probe.loadError;
			return false;
		}
		Surface* previousSurface = GFX->surface;
		Matrix previousProjection = GFX->matrixP;
		Matrix previousViewProjection = GFX->matrixVP;
		QVector3D originalPosition = currentScene->camera.position;
		QMatrix4x4 originalShadowView = shadowModelView;
		QMatrix4x4 originalShadowProjection = shadowProjection;
		QMatrix4x4 originalCasterView = shadowCasterModelView;
		QVector3D originalOrigin = shadowOrigin;
		Surface output(QSize(128, 128), false, true);
		QVector<float> originalSamples(128 * 128 * 4);
		QVector<float> movedSamples(originalSamples.size());
		QVector<Surface*> colors(ShaderPackRouting::AttachmentCount, clearSurface);
		float lightCosine = std::abs(GetShaderEnvironment().sunDirection.y());
		probe.BeginUse();
		QVector3D probeOrigin(-4.0f, 0.001f, -4.0f);
		if (!requiresFixtureContact)
		{
			probeOrigin += shadowOrigin;
		}
		probe.SubmitVec3(probe.GetUniformIndex("miProbeOrigin"), probeOrigin.x(), probeOrigin.y(), probeOrigin.z());
		probe.SubmitFloat(probe.GetUniformIndex("miProbeNoL"), lightCosine);
		probe.EndUse();
		previousSurface->EndUse();
		GFX->surface = &output;
		bool hasRendered = output.BeginUse() && ApplyShader(&probe, previousSurface, colors);
		if (hasRendered)
		{
			output.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(originalSamples.data()));
			currentScene->camera.position += QVector3D(30.0f, 40.0f, -20.0f);
			UpdateShadowMatrices();
			// Rerender real pack casters too; a stable CPU matrix alone cannot prove producer/receiver agreement.
			auto previousObserver = diagnosticObserver;
			diagnosticObserver = {};
			hasRendered = RenderShadows(previousSurface, *activeShadowTarget, colors);
			diagnosticObserver = previousObserver;
			if (hasRendered)
			{
				hasRendered = ApplyShader(&probe, previousSurface, colors);
			}
			if (hasRendered)
			{
				output.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(movedSamples.data()));
			}
		}
		output.EndUse();
		GFX->surface = previousSurface;
		bool hasRestored = previousSurface->BeginUse();
		GFX->matrixP = previousProjection;
		GFX->matrixVP = previousViewProjection;
		currentScene->camera.position = originalPosition;
		shadowModelView = originalShadowView;
		shadowProjection = originalShadowProjection;
		shadowCasterModelView = originalCasterView;
		shadowOrigin = originalOrigin;
		if (!hasRendered || !hasRestored)
		{
			error = "The BSL fixed-world receiver probe could not render or restore its target.";
			return false;
		}
		for (int sampleIndex = 0; sampleIndex < originalSamples.size(); sampleIndex++)
		{
			if (!std::isfinite(originalSamples[sampleIndex]) || !std::isfinite(movedSamples[sampleIndex]))
			{
				error = "The BSL shadow receiver produced nonfinite samples.";
				return false;
			}
			float difference = std::abs(originalSamples[sampleIndex] - movedSamples[sampleIndex]);
			maximumDifference = std::max(maximumDifference, difference);
		}
		// The fixture cube spans [-1,1] in X/Z and touches Y=0. The noon light casts toward negative Z.
		// This receiver is 0.094 blocks behind its foot; CopyData returns rows in top-to-bottom order.
		int contactSample = ((127 - 46) * 128 + 64) * 4;
		contactShadow = originalSamples[contactSample];
		int litSample = ((127 - 64) * 128 + 112) * 4;
		if (requiresFixtureContact && (contactShadow > 0.25f || originalSamples[litSample] < 0.75f))
		{
			error = "BSL lost the cube's contact shadow or shadowed the exposed floor: " + QString::number(contactShadow);
			return false;
		}
		if (maximumDifference > 0.01f)
		{
			error = "BSL changed the shadow of a fixed world point after camera motion: " + QString::number(maximumDifference);
			return false;
		}
		return true;
	}

	bool ShaderPackRenderer::CheckShadowBuffers(QString& error, int& occupiedPixels)
	{
		occupiedPixels = 0;
		if (!shadowShader || (currentScene && currentScene->geometry.isEmpty()))
		{
			return true;
		}
		if (!activeShadowTarget || !activeShadowTarget->shadowDepthTexture)
		{
			error = "The pack has a shadow program but no completed shadow depth map.";
			return false;
		}
		QSize size = activeShadowTarget->shadowDepthSize;
		QVector<float> depths(size.width() * size.height());
		GLint previousTexture = 0;
		GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		GFX->glBindTexture(GL_TEXTURE_2D, activeShadowTarget->shadowDepthTexture);
		GFX->glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
		GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);
		int probePixel = -1;
		for (int pixelIndex = 0; pixelIndex < depths.size(); pixelIndex++)
		{
			float depth = depths[pixelIndex];
			if (!std::isfinite(depth) || depth < 0.0f || depth > 1.0f)
			{
				error = "The shadow map contains invalid depth values.";
				return false;
			}
			if (depth < 0.99f)
			{
				occupiedPixels++;
				if (probePixel < 0 && depth > 0.01f)
				{
					probePixel = pixelIndex;
				}
			}
		}
		if (probePixel < 0)
		{
			error = "The actual shadow program did not write any scene geometry to its depth map.";
			return false;
		}
		Shader probe("shadow_sampler_probe", Shader::PRIMITIVE, false, false);
		QString vertex = "// Uses the renderer's actual post quad.\nvoid main()\n{\n"
			"    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
		QString fragment = "uniform sampler2DShadow shadowtex0;\nuniform sampler2D shadowtex1;\n"
			"uniform vec2 probeCoordinate;\nuniform float probeDepth;\n"
			"// Tests both sides of the actual stored depth with a comparison sampler beside raw depth.\n"
			"void main()\n{\n    float storedDepth = texture2D(shadowtex1, probeCoordinate).r;\n"
			"    float lit = shadow2D(shadowtex0, vec3(probeCoordinate, probeDepth - 0.005)).r;\n"
			"    float occluded = shadow2D(shadowtex0, vec3(probeCoordinate, probeDepth + 0.005)).r;\n"
			"    gl_FragColor = vec4(storedDepth, lit, occluded, 1.0);\n}\n";
		probe.LoadPackCode(vertex, fragment);
		if (!probe.IsLoaded())
		{
			error = "Shadow sampler probe: " + probe.loadError;
			return false;
		}
		Surface* previousSurface = GFX->surface;
		Shader* previousShader = GFX->shader;
		Matrix savedProjection = GFX->matrixP;
		Matrix savedViewProjection = GFX->matrixVP;
		Surface output(QSize(1, 1), false, true);
		previousSurface->EndUse();
		GFX->surface = &output;
		bool hasOutput = output.BeginUse();
		probe.BeginUse();
		float probeX = (static_cast<float>(probePixel % size.width()) + 0.5f) / size.width();
		float probeY = (static_cast<float>(probePixel / size.width()) + 0.5f) / size.height();
		probe.SubmitVec2(probe.GetUniformIndex("probeCoordinate"), probeX, probeY);
		probe.SubmitFloat(probe.GetUniformIndex("probeDepth"), depths[probePixel]);
		probe.EndUse();
		QVector<Surface*> colors(ShaderPackRouting::AttachmentCount, clearSurface);
		bool hasRendered = hasOutput && ApplyShader(&probe, previousSurface, colors);
		float pixel[4] = {};
		if (hasRendered)
		{
			output.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(pixel));
		}
		output.EndUse();
		GFX->surface = previousSurface;
		bool hasRestored = previousSurface->BeginUse();
		GFX->matrixP = savedProjection;
		GFX->matrixVP = savedViewProjection;
		GFX->shader = previousShader;
		if (previousShader)
		{
			previousShader->BeginUse();
		}
		if (!hasRendered || !hasRestored || std::abs(pixel[0] - depths[probePixel]) > 0.0001f ||
			pixel[1] < 0.999f || pixel[2] > 0.001f)
		{
			error = "Raw and comparison shadow samplers did not read the actual scene depth consistently.";
			return false;
		}
		return true;
	}

	bool ShaderPackRenderer::CheckArchiveGeometryStages(QString& error, Surface& source, Surface& target)
	{
		QTemporaryDir fixtureDirectory;
		if (!fixtureDirectory.isValid())
		{
			error = "Could not create the geometry-stage archive fixture.";
			return false;
		}
		QByteArray geometryBody =
			"layout(triangles) in;\nlayout(triangle_strip, max_vertices = 3) out;\n"
			"flat out float stageValue;\n"
			"// Copies each input triangle and supplies data only this stage can produce.\n"
			"void main()\n{\n"
			"    for (int vertexIndex = 0; vertexIndex < 3; vertexIndex++)\n    {\n"
			"        gl_Position = gl_in[vertexIndex].gl_Position;\n"
			"        stageValue = PROBE_VALUE;\n        EmitVertex();\n    }\n"
			"    EndPrimitive();\n}\n";
		QByteArray terrainVertex = "#version 330 compatibility\n"
			"// Supplies native mesh positions to the geometry stage.\n"
			"void main()\n{\n    gl_Position = gl_Vertex;\n}\n";
		QByteArray postVertex = "#version 330 compatibility\n"
			"// Converts the production normalized quad into clip coordinates.\n"
			"void main()\n{\n    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
		QByteArray meshFragment = "#version 330 compatibility\n"
			"flat in float stageValue;\nuniform ATLAS_TYPE atlasSize;\nuniform float alphaTestRef;\nuniform sampler2D gaux1;\nlayout(location = 0) out vec4 color;\n"
			"/* DRAWBUFFERS:0 */\n"
			"// Exposes both geometry-stage data and the bound physical texture dimensions.\n"
			"void main()\n{\n    float resourceWidth = float(textureSize(gaux1, 0).x) / 1000.0;\n"
			"    color = vec4(stageValue + alphaTestRef + resourceWidth, vec2(atlasSize) / 16.0, 1.0);\n}\n";
		QByteArray postFragment = "#version 330 compatibility\n"
			"flat in float stageValue;\nuniform float rainStrength;\nuniform float thunderStrength;\n"
			"uniform float wetness;\nuniform float weatherProbe;\nout vec4 color;\n/* DRAWBUFFERS:0 */\n"
			"// Exposes geometry data, native weather uniforms, and a weather-dependent custom expression.\n"
			"void main()\n{\n    color = vec4(stageValue, rainStrength + wetness, thunderStrength + weatherProbe, 1.0);\n}\n";
		QMap<QString, QByteArray> entries;
		entries.insert("shaders/probe_geometry.glsl", geometryBody);
		entries.insert("shaders/shaders.properties", "program.composite1.enabled=false\n"
			"texture.gbuffers.gaux1=minecraft:textures/atlas/blocks.png\n"
			"uniform.float.weatherProbe=rainStrength+thunderStrength\n");
		const QStringList stages = {"gbuffers_terrain", "gbuffers_water", "deferred", "composite", "final"};
		for (int stageIndex = 0; stageIndex < stages.size(); stageIndex++)
		{
			QString prefix = "shaders/" + stages[stageIndex];
			bool isMeshStage = stageIndex < 2;
			entries.insert(prefix + ".vsh", isMeshStage ? terrainVertex : postVertex);
			QByteArray fragmentSource = isMeshStage ? meshFragment : postFragment;
			fragmentSource.replace("ATLAS_TYPE", stageIndex == 0 ? "ivec2" : "vec2");
			entries.insert(prefix + ".fsh", fragmentSource);
			QByteArray stageValue = QByteArray::number(static_cast<double>(stageIndex + 1) / 8.0);
			entries.insert(prefix + ".gsh", "#version 330 compatibility\n#define PROBE_VALUE " + stageValue +
				"\n#include \"/probe_geometry.glsl\"\n");
		}
		entries.insert("shaders/composite1.vsh", postVertex);
		entries.insert("shaders/composite1.fsh", postFragment);
		entries.insert("shaders/composite1.gsh", "#version 330 compatibility\n#error Disabled stage must not compile\n");
		QString archivePath = fixtureDirectory.filePath("geometry-stages.zip");
		int zipErrorCode = 0;
		QByteArray archivePathUtf8 = archivePath.toUtf8();
		zip_t* archive = zip_open(archivePathUtf8.constData(), ZIP_CREATE | ZIP_TRUNCATE, &zipErrorCode);
		if (!archive)
		{
			error = "Could not open the geometry-stage fixture ZIP: " + QString::number(zipErrorCode);
			return false;
		}
		// Discards a partially written archive on failure; a successful close clears the handle.
		auto discardArchive = qScopeGuard([&archive]
		{
			if (archive)
			{
				zip_discard(archive);
			}
		});
		for (auto entry = entries.constBegin(); entry != entries.constEnd(); entry++)
		{
			const QByteArray& data = entry.value();
			zip_source_t* zipSource = zip_source_buffer(archive, data.constData(), data.size(), 0);
			if (!zipSource)
			{
				error = "Could not prepare geometry-stage ZIP data.";
				return false;
			}
			QByteArray entryName = entry.key().toUtf8();
			if (zip_file_add(archive, entryName.constData(), zipSource, ZIP_FL_ENC_UTF_8) < 0)
			{
				zip_source_free(zipSource);
				error = "Could not add geometry-stage ZIP entry: " + entry.key();
				return false;
			}
		}
		if (zip_close(archive) != 0)
		{
			error = "Could not save the geometry-stage fixture ZIP.";
			return false;
		}
		archive = nullptr;
		ShaderPackRenderer renderer;
		if (!renderer.Open(archivePath, error))
		{
			error.prepend("Geometry-stage archive load failed: ");
			return false;
		}
		renderer.BeginScene(target.id, false);
		renderer.currentScene->nativeUnitsPerBlock = 1.0f;
		renderer.currentScene->isNativeZUp = false;
		renderer.currentScene->environment.rainStrength = 0.125f;
		renderer.currentScene->environment.thunderStrength = 0.25f;
		// Direct stage probes bypass ApplyToCurrentSurface, which normally evaluates expressions once per frame.
		ShaderPackUniforms::SmoothHistory weatherHistory;
		renderer.EvaluateCustomUniforms(target.size, weatherHistory);
		ShaderPackGeometryDraw draw;
		draw.vertices = QOpenGLBuffer(QOpenGLBuffer::VertexBuffer);
		draw.indices = QOpenGLBuffer(QOpenGLBuffer::IndexBuffer);
		if (!draw.vertices.create() || !draw.indices.create())
		{
			error = "Could not allocate geometry-stage fixture mesh.";
			return false;
		}
		const Vertex vertices[] = {
			Vertex(-1, -1, 0, 0, 0, 1, -1, 1, 0, 0, false, false, 0, false),
			Vertex(3, -1, 0, 0, 0, 1, -1, 1, 1, 0, false, false, 0, false),
			Vertex(-1, 3, 0, 0, 0, 1, -1, 1, 0, 1, false, false, 0, false)
		};
		const uint32_t indices[] = {0, 1, 2};
		draw.vertices.bind();
		draw.vertices.allocate(vertices, sizeof(vertices));
		draw.vertices.release();
		draw.indices.bind();
		draw.indices.allocate(indices, sizeof(indices));
		draw.indices.release();
		draw.indexCount = 3;
		Surface firstAlbedo(QSize(7, 3), false, true);
		Surface secondAlbedo(QSize(5, 9), false, true);
		QVector<ShaderPackGeometryDraw> geometry = {draw};
		QVector<Shader*> shaders = {renderer.geometryShader, renderer.waterShader};
		shaders += renderer.postShaders;
		if (shaders.size() != stages.size())
		{
			error = "The archive did not select all geometry-stage probes or compiled a disabled stage.";
			return false;
		}
		GFX->surface = &target;
		target.BeginUse();
		for (int stageIndex = 0; stageIndex < shaders.size(); stageIndex++)
		{
			bool isMeshStage = stageIndex < 2;
			int variantCount = isMeshStage ? 3 : 1;
			for (int variantIndex = 0; variantIndex < variantCount; variantIndex++)
			{
				Surface* albedo = variantIndex == 0 ? &firstAlbedo : &secondAlbedo;
				bool usesFallback = variantIndex == 2;
				geometry[0].albedoTexture = usesFallback ? 0 : albedo->frameBuffer->GetColorTexId();
				geometry[0].isWater = stageIndex == 1;
				QSize expectedSize = usesFallback ? QSize(1, 1) : albedo->size;
				GFX->ClearColor(QColor(0, 0, 0, 0));
				if (!renderer.ApplyShader(shaders[stageIndex], &source, {}, isMeshStage ? &geometry : nullptr))
				{
					error = "Geometry-stage draw failed: " + renderer.GetLastRenderError();
					return false;
				}
				QVector<float> pixels(target.size.width() * target.size.height() * 4);
				target.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(pixels.data()));
				float expectedAlphaReference = isMeshStage ? 0.1f : 0.0f;
				float expectedResourceWidth = isMeshStage ?
					(usesFallback ? 0.001f : static_cast<float>(expectedSize.width()) / 1000.0f) : 0.0f;
				const float expected[] = {static_cast<float>(stageIndex + 1) / 8.0f + expectedAlphaReference + expectedResourceWidth,
					isMeshStage ? static_cast<float>(expectedSize.width()) / 16.0f : 0.25f,
					isMeshStage ? static_cast<float>(expectedSize.height()) / 16.0f : 0.625f, 1.0f};
				for (int sampleIndex = 0; sampleIndex < pixels.size(); sampleIndex++)
				{
					float sampleValue = pixels[sampleIndex];
					float expectedValue = expected[sampleIndex % 4];
					float difference = std::abs(sampleValue - expectedValue);
					if (!std::isfinite(sampleValue) || difference > 0.00001f)
					{
						error = "Archive geometry output/atlas size mismatch in " + stages[stageIndex] +
							", texture variant " + QString::number(variantIndex) + ", channel " + QString::number(sampleIndex % 4) +
							": got " + QString::number(sampleValue) + ", expected " + QString::number(expectedValue);
						return false;
					}
				}
			}
		}
		return true;
	}

	bool ShaderPackRenderer::CheckTemporalBuffers(QString& error)
	{
		ShaderPackRenderer renderer;
		Surface input(QSize(1, 1), false, true);
		Surface preview(QSize(16, 16), false, true);
		Surface exportTarget(QSize(16, 16), false, true);
		Surface* previousSurface = GFX->surface;
		Shader* previousShader = GFX->shader;
		Matrix previousModel = GFX->matrixM;
		Matrix previousView = GFX->matrixV;
		Matrix previousProjection = GFX->matrixP;
		Matrix previousViewProjection = GFX->matrixVP;
		// Exercises the production attachment allocator, clearing, flip state, and frame commit path.
		auto runChecks = [&]()
		{
			QString vertexSource = "#version 330 compatibility\n"
				"out vec2 probeCoordinate;\n"
				"// Draws the actual normalized post-processing quad.\n"
				"void main()\n{\n    probeCoordinate = gl_Vertex.xy;\n"
				"    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
			QString compositeSource = "#version 330 compatibility\n"
				"uniform sampler2D colortex5;\nuniform sampler2D colortex3;\n"
				"uniform usampler2D colortex1;\nuniform isampler2D colortex2;\n"
				"uniform float viewWidth;\nuniform float viewHeight;\nin vec2 probeCoordinate;\n"
				"layout(location = 0) out vec4 historyOutput;\nlayout(location = 1) out vec4 clearOutput;\n"
				"/* RENDERTARGETS: 5,3 */\n"
				"// Increments retained history and checks float/signed/unsigned clear values.\n"
				"void main()\n{\n"
				"    float previous = texelFetch(colortex5, ivec2(0), 0).r;\n"
				"    bool isClearValid = texelFetch(colortex1, ivec2(0), 0).r == 3u;\n"
				"    isClearValid = isClearValid && texelFetch(colortex2, ivec2(0), 0).r == -3;\n"
				"    isClearValid = isClearValid && texelFetch(colortex3, ivec2(0), 0).r == 0.125;\n"
				"    ivec2 historySize = textureSize(colortex5, 0);\n"
				"    isClearValid = isClearValid && textureSize(colortex1, 0) == ivec2(3, 2);\n"
				"    isClearValid = isClearValid && historySize == ivec2(vec2(viewWidth, viewHeight) * 0.5);\n"
				"    vec2 pixelDifference = abs(probeCoordinate * vec2(historySize) - gl_FragCoord.xy);\n"
				"    isClearValid = isClearValid && all(lessThan(pixelDifference, vec2(0.01)));\n"
				"    historyOutput = vec4(previous + 0.25, float(isClearValid), 0.0, 1.0);\n"
				"    clearOutput = vec4(0.875);\n}\n";
			QString computeDefine = Shader::gl43Supported ? "#define MI_TEST_COMPUTE 1\n" : "#define MI_TEST_COMPUTE 0\n";
			QString finalSource = "#version 330 compatibility\n" + computeDefine + "uniform sampler2D colortex5;\n"
				"#if MI_TEST_COMPUTE\nuniform sampler2D colortex3;\nuniform usampler2D colortex1;\n"
				"uniform float viewWidth;\n#endif\n"
				"uniform int frameCounter;\nout vec4 color;\n"
				"// Exposes retained history, clear correctness, and target-local frame count.\n"
				"void main()\n{\n"
				"    ivec2 lastPixel = textureSize(colortex5, 0) - ivec2(1);\n"
				"    vec4 history = texelFetch(colortex5, lastPixel, 0);\n"
				"#if MI_TEST_COMPUTE\n"
				"    vec4 computed = texelFetch(colortex3, lastPixel, 0);\n"
				"    bool isComputedValid = abs(computed.r - history.r) < 0.00001;\n"
				"    isComputedValid = isComputedValid && computed.g == float(frameCounter);\n"
				"    isComputedValid = isComputedValid && computed.b == viewWidth / 16.0;\n"
				"    isComputedValid = isComputedValid && texelFetch(colortex1, ivec2(2, 1), 0).r == 0xDEADBEEFu;\n"
				"    if (!isComputedValid)\n    {\n        color = vec4(computed.rgb, 0.0);\n        return;\n    }\n"
				"    history.g *= float(isComputedValid);\n#endif\n"
				"    color = vec4(history.rg, float(frameCounter) / 16.0, 1.0);\n}\n";
			Shader* composite = new Shader("shaderpack_temporal_probe", Shader::PRIMITIVE, false, false);
			Shader* final = new Shader("shaderpack_temporal_final", Shader::PRIMITIVE, false, false);
			renderer.postShaders = {composite, final};
			renderer.finalShader = final;
			composite->LoadPackCode(vertexSource, compositeSource);
			final->LoadPackCode(vertexSource, finalSource);
			if (!composite->IsLoaded() || !final->IsLoaded())
			{
				error = "Temporal probe compilation failed: " + composite->loadError + final->loadError;
				return false;
			}
			if (Shader::gl43Supported)
			{
				QString relativeCompute = "#version 430\nlayout(local_size_x = 4, local_size_y = 4) in;\n"
					"const vec2 workGroupsRender = vec2(0.5);\n"
					"layout(rgba32f) uniform image2D colorimg3;\nuniform sampler2D colortex5;\n"
					"uniform int frameCounter;\nuniform float viewWidth;\n"
					"// Writes every reduced target pixel using current history and full-scene frame uniforms.\n"
					"void main()\n{\n    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);\n"
					"    if (any(greaterThanEqual(pixel, imageSize(colorimg3))))\n    {\n        return;\n    }\n"
					"    float history = texelFetch(colortex5, pixel, 0).r;\n"
					"    imageStore(colorimg3, pixel, vec4(history, float(frameCounter), viewWidth / 16.0, 1.0));\n}\n";
				QString fixedCompute = "#version 430\nlayout(local_size_x = 4, local_size_y = 2) in;\n"
					"const ivec3 workGroups = ivec3(1);\nlayout(rgba32ui) uniform uimage2D colorimg1;\n"
					"// Preserves an exact unsigned 32-bit image value for the following graphics consumer.\n"
					"void main()\n{\n    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);\n"
					"    if (all(lessThan(pixel, imageSize(colorimg1))))\n    {\n"
					"        imageStore(colorimg1, pixel, uvec4(0xDEADBEEFu));\n    }\n}\n";
				Shader* relative = new Shader("shaderpack_compute_relative_probe", Shader::PRIMITIVE, false, false);
				Shader* fixed = new Shader("shaderpack_compute_fixed_probe", Shader::PRIMITIVE, false, false);
				renderer.postShaders.insert(1, relative);
				renderer.postShaders.insert(2, fixed);
				relative->LoadComputeCode(relativeCompute);
				fixed->LoadComputeCode(fixedCompute);
				if (!relative->IsLoaded() || !fixed->IsLoaded())
				{
					error = "Compute probe compilation failed: " + relative->loadError + fixed->loadError;
					return false;
				}
			}
			renderer.displaySurface = new Surface({}, false, true);
			renderer.clearSurface = new Surface({}, false, true);
			ShaderPackGL::ColorFormat unsignedFormat;
			ShaderPackGL::ColorFormat signedFormat;
			ShaderPackGL::FindColorFormat("RGBA32UI", unsignedFormat);
			ShaderPackGL::FindColorFormat("RGBA32I", signedFormat);
			renderer.colorFormats.insert(1, unsignedFormat);
			renderer.colorFormats.insert(2, signedFormat);
			renderer.colorClearColors.insert(1, QVector4D(3.0f, 0.0f, 0.0f, 0.0f));
			renderer.colorClearColors.insert(2, QVector4D(-3.0f, 0.0f, 0.0f, 0.0f));
			renderer.colorClearColors.insert(3, QVector4D(0.125f, 0.0f, 0.0f, 0.0f));
			renderer.colorClearColors.insert(5, QVector4D(0.25f, 0.0f, 0.0f, 0.0f));
			renderer.colorClearEnabled.insert(5, false);
			ShaderPackProperties sizes;
			if (!sizes.Parse("size.buffer.colortex1=3 2\nsize.buffer.colortex3=0.5 0.5\nsize.buffer.colortex5=0.5 0.5\n", error) ||
				!sizes.GetBufferSizes(renderer.colorSizes, error))
			{
				return false;
			}
			GFX->surface = &input;
			input.BeginUse();
			const float nativeAlpha = 128.0f / 255.0f;
			GFX->ClearColor(QColor(0, 0, 0, 128));
			// Check material selection independently of native sampler reflection: the color-only
			// shader deliberately has no normal/specular uniforms, as in real preview captures.
			Shader nativeMaterial("native_material_capture_probe", Shader::VERTEX_BUFFER, false, false);
			nativeMaterial.LoadCode(
				"attribute vec3 in_Position;\n// Supplies a native position for capture.\n"
				"void main()\n{\n    gl_Position = vec4(in_Position, 1.0);\n}\n",
				"// Deliberately omits material samplers from the color program.\n"
				"void main()\n{\n    gl_FragColor = vec4(1.0);\n}\n", false);
			if (!nativeMaterial.IsLoaded())
			{
				error = "Native material capture probe: " + nativeMaterial.loadError;
				return false;
			}
			Sprite materialSprite(&input, QPoint());
			materialSprite.frames[0]->MoveToTexturePage();
			QOpenGLBuffer materialVertices(QOpenGLBuffer::VertexBuffer);
			QOpenGLBuffer materialIndices(QOpenGLBuffer::IndexBuffer);
			if (!materialVertices.create() || !materialIndices.create())
			{
				error = "Could not allocate material capture probe buffers.";
				return false;
			}
			renderer.BeginScene(preview.id, false);
			renderer.BeginGeometryCapture();
			renderer.SetMaterialTexture(materialSprite.id, "Normal", false, true);
			renderer.SetMaterialTexture(input.id, "Material", true, false);
			renderer.BindGeometryMesh(&materialVertices, &materialIndices);
			renderer.CaptureGeometryDraw(&nativeMaterial, 3);
			renderer.SetMaterialTexture(0, "Normal", false, false);
			renderer.SetMaterialTexture(0, "Material", false, false);
			renderer.CaptureGeometryDraw(&nativeMaterial, 3);
			const QVector<ShaderPackGeometryDraw>& captured = renderer.currentScene->geometry;
			TexturePageLocation* materialLocation = TexturePageLocation::Find(materialSprite.GetTexture(0));
			bool hasMaterialCapture = captured.size() == 2 && materialLocation;
			if (hasMaterialCapture)
			{
				const ShaderPackGeometryDraw& mapped = captured[0];
				const ShaderPackGeometryDraw& plain = captured[1];
				hasMaterialCapture = mapped.normalMap.texture == materialLocation->page->GetTexture()->GetId() &&
					mapped.normalMap.uvRect.z() == materialLocation->uvRect.w && mapped.normalMap.hasFiltering &&
					mapped.specularMap.texture == input.frameBuffer->GetColorTexId() &&
					plain.normalMap.texture == 0 && plain.specularMap.texture == 0;
			}
			renderer.isCapturingGeometry = false;
			renderer.BindGeometryMesh(nullptr, nullptr);
			renderer.currentScene->geometry.clear();
			if (!hasMaterialCapture)
			{
				error = "Native material maps were dropped, mispacked, or leaked into the next object.";
				return false;
			}
			// Renders a synthetic history frame and checks every output pixel using the production path.
			auto renderFrame = [&](Surface& target, float expectedHistory, int expectedFrame, bool expectsSuccess = true,
				const QString& expectedError = "incompatible attachment storage")
			{
				renderer.BeginScene(target.id, false);
				// This probe covers color history; separate diagnostics exercise hardware camera/depth capture.
				renderer.currentScene->isValid = true;
				renderer.currentScene->captureSize = target.size;
				GFX->surface = &target;
				target.BeginUse();
				std::array<GLint, 6> previousImage = {};
				const GLenum imageStateNames[] = {GL_IMAGE_BINDING_NAME, GL_IMAGE_BINDING_LEVEL, GL_IMAGE_BINDING_LAYERED,
					GL_IMAGE_BINDING_LAYER, GL_IMAGE_BINDING_ACCESS, GL_IMAGE_BINDING_FORMAT};
				GLuint sentinelTexture = static_cast<GLuint>(input.frameBuffer->GetColorTexId());
				if (Shader::gl43Supported)
				{
					for (int stateIndex = 0; stateIndex < 6; stateIndex++)
					{
						Shader::gl43Core->glGetIntegeri_v(imageStateNames[stateIndex], 0, &previousImage[stateIndex]);
					}
					Shader::gl43Core->glBindImageTexture(0, sentinelTexture, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32F);
				}
				bool isApplied = renderer.ApplyToCurrentSurface(&input, true);
				bool hasRestoredImage = true;
				if (Shader::gl43Supported)
				{
					const GLint expectedImage[] = {static_cast<GLint>(sentinelTexture), 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA32F};
					for (int stateIndex = 0; stateIndex < 6; stateIndex++)
					{
						GLint actual = 0;
						Shader::gl43Core->glGetIntegeri_v(imageStateNames[stateIndex], 0, &actual);
						hasRestoredImage = hasRestoredImage && actual == expectedImage[stateIndex];
					}
					Shader::gl43Core->glBindImageTexture(0, previousImage[0], previousImage[1], static_cast<GLboolean>(previousImage[2]),
						previousImage[3], previousImage[4], previousImage[5]);
				}
				if (!hasRestoredImage)
				{
					error = "Compute dispatch did not restore the caller's image binding, access mode, or format.";
					return false;
				}
				if (!expectsSuccess)
				{
					return !isApplied && renderer.GetLastRenderError().contains(expectedError);
				}
				if (!isApplied)
				{
					error = "Temporal probe rendering failed: " + renderer.GetLastRenderError();
					return false;
				}
				int sampleCount = target.size.width() * target.size.height() * 4;
				QVector<float> pixels(sampleCount);
				target.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(pixels.data()));
				const float expected[] = {expectedHistory, 1.0f, static_cast<float>(expectedFrame) / 16.0f, nativeAlpha};
				for (int sampleIndex = 0; sampleIndex < sampleCount; sampleIndex++)
				{
					float value = pixels[sampleIndex];
					if (!std::isfinite(value) || std::abs(value - expected[sampleIndex % 4]) > 0.00001f)
					{
						error = "Temporal/compute probe lost a retained/cleared pixel or frame uniform. Output: " +
							QString::number(pixels[0]);
						for (int channel = 1; channel < 4; channel++)
						{
							error += "," + QString::number(pixels[channel]);
						}
						error += "; expected history " + QString::number(expectedHistory) + ", frame " + QString::number(expectedFrame);
						return false;
					}
				}
				return true;
			};
			if (!renderFrame(preview, 0.5f, 0) || !renderFrame(preview, 0.75f, 1) ||
				!renderFrame(exportTarget, 0.5f, 0) || !renderFrame(preview, 1.0f, 2))
			{
				return false;
			}
			preview.Resize(QSize(8, 8));
			if (!renderFrame(preview, 0.5f, 0) || !renderFrame(exportTarget, 0.75f, 1))
			{
				return false;
			}
			renderer.ReleaseScene(preview.id);
			if (renderer.colorTargets.size() != 1 || !renderFrame(preview, 0.5f, 0))
			{
				error = "Released color-target history was retained or affected another target.";
				return false;
			}
			Shader* incompatible = new Shader("shaderpack_failed_history_probe", Shader::PRIMITIVE, false, false);
			QString incompatibleSource = "#version 330 compatibility\nuniform usampler2D colortex5;\nout vec4 color;\n"
				"// Deliberately requires an incompatible input after the preceding pass has already written.\n"
				"void main()\n{\n    color = vec4(texelFetch(colortex5, ivec2(0), 0));\n}\n";
			incompatible->LoadPackCode(vertexSource, incompatibleSource);
			renderer.postShaders.insert(1, incompatible);
			if (!incompatible->IsLoaded() || !renderFrame(preview, 0.0f, 0, false))
			{
				error = "The temporal failure probe did not reject an incompatible input.";
				return false;
			}
			renderer.postShaders.removeAt(1);
			delete incompatible;
			if (!renderFrame(preview, 0.5f, 0) || !renderFrame(exportTarget, 1.0f, 2))
			{
				return false;
			}
			if (Shader::gl43Supported)
			{
				Shader* invalidCompute = new Shader("shaderpack_invalid_compute_probe", Shader::PRIMITIVE, false, false);
				renderer.postShaders.insert(1, invalidCompute);
				QString invalidStorage = "#version 430\nlayout(local_size_x = 1) in;\n"
					"const ivec3 workGroups = ivec3(1);\nlayout(rgba32ui) uniform uimage2D colorimg3;\n"
					"// Deliberately requests unsigned access to a floating-point scene image.\n"
					"void main()\n{\n    imageStore(colorimg3, ivec2(0), uvec4(1u));\n}\n";
				invalidCompute->LoadComputeCode(invalidStorage);
				if (!invalidCompute->IsLoaded() || !renderFrame(preview, 0.0f, 0, false, "incompatible numeric storage"))
				{
					error = "The compute image numeric-class failure was not rejected cleanly.";
					return false;
				}
				QString invalidGroups = "#version 430\nlayout(local_size_x = 1) in;\n"
					"const ivec3 workGroups = ivec3(0);\nlayout(rgba32f) uniform image2D colorimg3;\n"
					"// Deliberately requests a zero-sized dispatch after an image has been bound.\n"
					"void main()\n{\n    imageStore(colorimg3, ivec2(0), vec4(1.0));\n}\n";
				invalidCompute->LoadComputeCode(invalidGroups);
				if (!invalidCompute->IsLoaded() || !renderFrame(preview, 0.0f, 0, false, "Invalid compute dispatch"))
				{
					error = "The invalid compute dispatch did not fail with restored bindings.";
					return false;
				}
				renderer.postShaders.removeAt(1);
				delete invalidCompute;
				if (!renderFrame(preview, 0.5f, 0) || !renderFrame(exportTarget, 1.25f, 3))
				{
					return false;
				}
			}
			renderer.ReleaseScene(preview.id);
			renderer.ReleaseScene(exportTarget.id);
			return renderer.colorTargets.empty() && CheckArchiveGeometryStages(error, input, preview);
		};
		bool hasPassed = runChecks();
		GFX->SubmitBatch();
		GFX->ResetMRT();
		if (GFX->surface)
		{
			GFX->surface->EndUse();
		}
		GFX->surface = previousSurface;
		if (previousSurface)
		{
			previousSurface->BeginUse();
		}
		GFX->shader = previousShader;
		if (previousShader)
		{
			previousShader->BeginUse();
		}
		GFX->matrixM = previousModel;
		GFX->matrixV = previousView;
		GFX->matrixP = previousProjection;
		GFX->matrixVP = previousViewProjection;
		return hasPassed;
	}
#endif

	QStringList ShaderPackRenderer::GetEditorOptionOverrides() const
	{
		return usesNormalOffsetShadowBias ? QStringList({"SHADOW_BIAS=1 (BSL normal-offset shadows)"}) : QStringList();
	}

	int ShaderPackRenderer::GetGeneratedNoiseResolution() const
	{
		return hasGeneratedNoise ? noiseResolution : 0;
	}

	bool ShaderPackRenderer::HasFiniteProjectionGuard() const
	{
		return hasFiniteProjectionGuard;
	}

	QStringList ShaderPackRenderer::GetComputePrograms() const
	{
		QStringList names;
		for (const Shader* shader : postShaders)
		{
			if (shader->usesPackCompute)
			{
				names.append(shader->name);
			}
		}
		return names;
	}

	IntType ShaderPackRenderer::GetComputeDispatchCount() const
	{
		return computeDispatchCount;
	}

	QStringList ShaderPackRenderer::GetLastSkippedPrograms() const
	{
		return lastSkippedPrograms;
	}

	BoolType ShaderPackRenderer::BeginScene(IntType targetId, BoolType keepPrevious)
	{
		isCapturingGeometry = false;
		if (!IsReady())
		{
			return false;
		}
		currentSceneTarget = targetId;
		currentScene = &sceneInputs.Select(targetId, keepPrevious);
		if (keepPrevious && currentScene->isValid)
		{
			Surface* targetSurface = FindSurface(targetId);
			bool hasMatchingSize = targetSurface && currentScene->captureSize == targetSurface->size;
			bool hasMatchingCamera = true;
			for (int elementIndex = 0; elementIndex < 16; elementIndex++)
			{
				float viewElement = static_cast<float>(GFX->matrixV.m[elementIndex]);
				float projectionElement = static_cast<float>(GFX->matrixP.m[elementIndex]);
				if (currentScene->nativeView.constData()[elementIndex] != viewElement ||
					currentScene->nativeProjection.constData()[elementIndex] != projectionElement)
				{
					hasMatchingCamera = false;
					break;
				}
			}
			currentScene->isValid = hasMatchingSize && hasMatchingCamera;
		}
		return currentScene->isValid;
	}

	BoolType ShaderPackRenderer::BeginGeometryCapture()
	{
#if API_OPENGL
		if (!IsReady() || !currentScene)
		{
			return false;
		}
		GFX->SubmitBatch();
		currentScene->geometry.clear();
		currentScene->isEyeInsideSceneryWater = false;
		isCapturingGeometry = true;
		isCapturingWater = false;
		currentNormalMap = ShaderPackMaterialTexture();
		currentSpecularMap = ShaderPackMaterialTexture();
		return true;
#else
		return false;
#endif
	}

	BoolType ShaderPackRenderer::IsCapturingGeometry() const
	{
		return isCapturingGeometry;
	}

	void ShaderPackRenderer::SetEnvironment(const ShaderPackEnvironment& environment)
	{
		if (currentScene)
		{
			currentScene->environment = environment;
		}
	}

	// Retains a material channel by asset ID; resolves its native texture page without changing shader sampler state.
	void ShaderPackRenderer::SetMaterialTexture(IntType assetId, const QString& type, bool isSurface, bool hasFiltering)
	{
#if API_OPENGL
		if (!isCapturingGeometry || (type != "Normal" && type != "Material"))
		{
			return;
		}
		GFX->SubmitBatch();
		ShaderPackMaterialTexture material;
		material.hasFiltering = hasFiltering;
		IntType textureId = 0;
		if (isSurface)
		{
			Surface* surface = FindSurface(assetId);
			if (surface)
			{
				textureId = surface->frameBuffer->GetColorTexId();
			}
		}
		else
		{
			Sprite* sprite = FindSprite(assetId);
			if (sprite)
			{
				textureId = sprite->GetTexture(0);
			}
		}
		if (!isSurface && textureId > 0)
		{
			TexturePageLocation* location = TexturePageLocation::Find(textureId);
			if (location)
			{
				textureId = location->page->GetTexture()->GetId();
				const UvRect& rect = location->uvRect;
				material.uvRect = QVector4D(rect.x, rect.y, rect.w, rect.h);
			}
		}
		material.texture = static_cast<unsigned int>(std::max<IntType>(0, textureId));
		if (type == "Normal")
		{
			currentNormalMap = material;
		}
		else
		{
			currentSpecularMap = material;
		}
#else
		Q_UNUSED(assetId);
		Q_UNUSED(type);
		Q_UNUSED(isSurface);
		Q_UNUSED(hasFiltering);
#endif
	}

	void ShaderPackRenderer::SetWaterMaterial(BoolType isWater)
	{
		if (isCapturingGeometry && isCapturingWater != isWater)
		{
			GFX->SubmitBatch();
		}
		isCapturingWater = isWater;
	}

	// Transforms the supplied camera to the active scenery's local coordinates and records containment.
	void ShaderPackRenderer::CheckSceneryWater(IntType bufferId, const VecType& cameraPosition)
	{
#if API_OPENGL
		if (!isCapturingGeometry || !currentScene || currentScene->isEyeInsideSceneryWater)
		{
			return;
		}
		const VertexBuffer* buffer = FindVertexBuffer(bufferId);
		if (!buffer || !buffer->HasWaterCells())
		{
			return;
		}
		float modelValues[16];
		GFX->matrixM.Copy(modelValues);
		// Matrix::Copy stores column-major values, which the QMatrix4x4 constructor reads as rows.
		QMatrix4x4 model = QMatrix4x4(modelValues).transposed();
		bool isInvertible = false;
		QMatrix4x4 inverse = model.inverted(&isInvertible);
		if (isInvertible)
		{
			QVector3D worldPosition(cameraPosition.x, cameraPosition.y, cameraPosition.z);
			QVector3D localPosition = inverse.map(worldPosition);
			VecType localEye(localPosition.x(), localPosition.y(), localPosition.z());
			currentScene->isEyeInsideSceneryWater = buffer->ContainsWater(localEye);
		}
#else
		Q_UNUSED(bufferId);
		Q_UNUSED(cameraPosition);
#endif
	}

#if API_OPENGL
	void ShaderPackRenderer::BindGeometryMesh(const QOpenGLBuffer* vertices, const QOpenGLBuffer* indices, const Bounds* bounds)
	{
		boundGeometryVertices = vertices;
		boundGeometryIndices = indices;
		boundGeometryBounds = bounds;
	}

	void ShaderPackRenderer::CaptureGeometryDraw(Shader* nativeShader, IntType indexCount)
	{
		if (!isCapturingGeometry || !currentScene || !boundGeometryVertices || !boundGeometryIndices ||
			!nativeShader || nativeShader->vertexFormat != Shader::VERTEX_BUFFER || indexCount <= 0)
		{
			return;
		}
		ShaderPackGeometryDraw draw;
		draw.isWater = isCapturingWater;
		draw.normalMap = currentNormalMap;
		draw.specularMap = currentSpecularMap;
		if (boundGeometryBounds)
		{
			const VecType& minimum = boundGeometryBounds->minPoint;
			const VecType& maximum = boundGeometryBounds->maxPoint;
			draw.boundsMinimum = QVector3D(minimum.x, minimum.y, minimum.z);
			draw.boundsMaximum = QVector3D(maximum.x, maximum.y, maximum.z);
			draw.hasBounds = !boundGeometryBounds->empty;
		}
		// Reads the same live per-object or static native values consumed by the submitted vertex shader.
		auto readNativeUniform = [nativeShader](const QString& name)
		{
			QVector4D value;
			IntType index = nativeShader->GetUniformIndex(name);
			if (index < 0)
			{
				return value;
			}
			const Shader::UniformState& uniform = nativeShader->uniforms[index];
			GLfloat components[4] = {};
			if (uniform.isStatic)
			{
				if (uniform.glLocation >= 0)
				{
					GFX->glGetUniformfv(nativeShader->program->programId(), uniform.glLocation, components);
				}
			}
			else if (nativeShader->batchBufferData && uniform.type >= Shader::FLOAT && uniform.type <= Shader::VEC4)
			{
				int componentCount = static_cast<int>(uniform.type - Shader::FLOAT) + 1;
				memcpy(components, nativeShader->batchBufferData + uniform.bufferOffset, componentCount * sizeof(GLfloat));
			}
			return QVector4D(components[0], components[1], components[2], components[3]);
		};
		draw.windMotion = QVector4D(readNativeUniform("uTime").x(), readNativeUniform("uWindSpeed").x(),
			readNativeUniform("uWindStrength").x(), readNativeUniform("uWindTerrain").x());
		QVector4D direction = readNativeUniform("uWindDirection");
		draw.windDirection = QVector4D(direction.x(), direction.y(), readNativeUniform("uWindDirectionalSpeed").x(),
			readNativeUniform("uWindDirectionalStrength").x());
		draw.windEnable = readNativeUniform("uWindEnable").x();
		draw.vertices = *boundGeometryVertices;
		draw.indices = *boundGeometryIndices;
		draw.indexCount = static_cast<int>(indexCount);
		const Matrix& nativeModel = GFX->matrixM;
		for (int columnIndex = 0; columnIndex < 4; columnIndex++)
		{
			for (int rowIndex = 0; rowIndex < 4; rowIndex++)
			{
				draw.model(rowIndex, columnIndex) = static_cast<float>(nativeModel.m[columnIndex * 4 + rowIndex]);
			}
		}
		IntType textureIndex = nativeShader->GetSamplerIndex("uTexture");
		if (textureIndex < 0)
		{
			textureIndex = nativeShader->GetSamplerIndex("_uBaseTexture");
		}
		if (textureIndex >= 0)
		{
			const Shader::SamplerState& sampler = nativeShader->samplerState[textureIndex];
			draw.albedoTexture = static_cast<GLuint>(std::max<IntType>(0, sampler.currentTexId));
			draw.uvRect = nativeShader->samplerUvRect[textureIndex];
			draw.hasRepeatingAlbedo = nativeShader->samplerRepeat[textureIndex] != 0;
			draw.hasFilteredAlbedo = sampler.filter;
			draw.hasAlbedoMipmaps = sampler.mipMap;
		}
		IntType tintIndex = nativeShader->GetUniformIndex("uBlendColor");
		if (tintIndex >= 0)
		{
			const Shader::UniformState& tint = nativeShader->uniforms[tintIndex];
			if (tint.type == Shader::VEC4 && tint.isStatic && tint.glLocation >= 0)
			{
				GLfloat components[4] = {};
				GFX->glGetUniformfv(nativeShader->program->programId(), tint.glLocation, components);
				draw.tint = QVector4D(components[0], components[1], components[2], components[3]);
			}
			else if (tint.type == Shader::VEC4 && nativeShader->batchBufferData)
			{
				// Captured submissions flush one object at a time, so object zero owns the native tint.
				GLfloat components[4] = {};
				memcpy(components, nativeShader->batchBufferData + tint.bufferOffset, sizeof(components));
				draw.tint = QVector4D(components[0], components[1], components[2], components[3]);
			}
		}
		draw.hasCulling = GFX->culling;
		draw.cullsFront = GFX->cullFront;
		currentScene->geometry.append(draw);
	}
#endif

	void ShaderPackRenderer::ReleaseScene(IntType targetId)
	{
		if (currentSceneTarget == targetId)
		{
			currentScene = nullptr;
			isCapturingGeometry = false;
		}
		sceneInputs.Release(targetId);
#if API_OPENGL
		colorTargets.erase(targetId);
#endif
	}

	BoolType ShaderPackRenderer::CaptureScene(RealType nearDistance, RealType farDistance,
		const VecType& cameraPosition, const Matrix& jitter, RealType nativeUnitsPerBlock, BoolType isZUp)
	{
#if API_OPENGL
		if (isCapturingGeometry)
		{
			GFX->SubmitBatch();
			isCapturingGeometry = false;
		}
		if (currentScene)
		{
			currentScene->isValid = false;
		}
		if (!IsReady() || !currentScene || !GFX->surface || !GFX->surface->frameBuffer->depthBuffer)
		{
			return false;
		}
		GFX->SubmitBatch();
		QMatrix4x4 nativeView;
		QMatrix4x4 nativeProjection;
		QMatrix4x4 nativeJitter;
		for (int columnIndex = 0; columnIndex < 4; columnIndex++)
		{
			for (int rowIndex = 0; rowIndex < 4; rowIndex++)
			{
				int elementIndex = columnIndex * 4 + rowIndex;
				nativeView(rowIndex, columnIndex) = static_cast<float>(GFX->matrixV.m[elementIndex]);
				nativeProjection(rowIndex, columnIndex) = static_cast<float>(GFX->matrixP.m[elementIndex]);
				nativeJitter(rowIndex, columnIndex) = static_cast<float>(jitter.m[elementIndex]);
			}
		}
		QMatrix4x4 jitteredProjection = nativeJitter * nativeProjection;
		QVector3D nativePosition(cameraPosition.x, cameraPosition.y, cameraPosition.z);
		QString error;
		bool hasCamera = currentScene->camera.SetFromNative(nativeView, jitteredProjection, nativePosition,
			nearDistance, farDistance, nativeUnitsPerBlock, isZUp, error);
		bool hasDepth = false;
		if (hasCamera)
		{
			hasDepth = currentScene->depth.Capture(GFX->surface->frameBuffer->glFboId, GFX->surface->size, error);
		}
		if (!hasCamera || !hasDepth)
		{
			if (!hasReportedSceneError)
			{
				WARNING("Shader pack scene capture: " + error);
				hasReportedSceneError = true;
			}
			return false;
		}
		hasReportedSceneError = false;
		currentScene->nativeView = nativeView;
		currentScene->nativeProjection = nativeProjection;
		currentScene->captureSize = GFX->surface->size;
		currentScene->nativeUnitsPerBlock = static_cast<float>(nativeUnitsPerBlock);
		currentScene->isNativeZUp = isZUp;
		currentScene->isValid = true;
		return true;
#else
		Q_UNUSED(nearDistance);
		Q_UNUSED(farDistance);
		Q_UNUSED(cameraPosition);
		Q_UNUSED(jitter);
		Q_UNUSED(nativeUnitsPerBlock);
		Q_UNUSED(isZUp);
		return false;
#endif
	}

	void ShaderPackRenderer::SubmitSceneUniforms(Shader* shader)
	{
		if (!currentScene || !currentScene->isValid)
		{
			return;
		}
		const ShaderPackCamera& sceneCamera = currentScene->camera;
		const ShaderPackCamera& previousCamera = currentScene->GetPreviousCamera();
		QMatrix4x4 currentView = sceneCamera.modelView;
		QMatrix4x4 previousView = previousCamera.modelView;
		QVector3D coordinateOrigin = sceneCamera.position;
		QVector3D previousOrigin = previousCamera.position;
		if (shader == shadowShader)
		{
			// Shadow casters use a scene-local origin to avoid cancelling a distant editor eye twice in pack GLSL.
			coordinateOrigin = shadowOrigin;
			previousOrigin = shadowOrigin;
			currentView.translate(shadowOrigin - sceneCamera.position);
			previousView.translate(shadowOrigin - previousCamera.position);
		}
		const QMatrix4x4 cameraMatrices[] = {
			currentView, currentView.inverted(),
			sceneCamera.projection, sceneCamera.projection.inverted(),
			previousView, previousCamera.projection
		};
		const QStringList matrixNames = {
			"gbufferModelView", "gbufferModelViewInverse", "gbufferProjection", "gbufferProjectionInverse",
			"gbufferPreviousModelView", "gbufferPreviousProjection"
		};
		for (int matrixIndex = 0; matrixIndex < matrixNames.size(); matrixIndex++)
		{
			Matrix uniformMatrix;
			const float* matrixElements = cameraMatrices[matrixIndex].constData();
			for (int elementIndex = 0; elementIndex < 16; elementIndex++)
			{
				uniformMatrix.m[elementIndex] = matrixElements[elementIndex];
			}
			shader->SubmitMat4(shader->GetUniformIndex(matrixNames[matrixIndex]), uniformMatrix);
		}
		shader->SubmitVec3(shader->GetUniformIndex("cameraPosition"),
			coordinateOrigin.x(), coordinateOrigin.y(), coordinateOrigin.z());
		shader->SubmitFloat(shader->GetUniformIndex("near"), sceneCamera.nearDistance);
		shader->SubmitFloat(shader->GetUniformIndex("far"), sceneCamera.farDistance);
		shader->SubmitVec3(shader->GetUniformIndex("previousCameraPosition"),
			previousOrigin.x(), previousOrigin.y(), previousOrigin.z());
		shader->SubmitFloat(shader->GetUniformIndex("frameTime"), currentScene->GetFrameTime(activeFrameMilliseconds));
		int frameIndex = static_cast<int>(currentScene->frameIndex % 2147483647);
		shader->SubmitInt(shader->GetUniformIndex("frameCounter"), frameIndex);
	}

#if API_OPENGL
	bool ShaderPackRenderer::LoadCustomTextures(const ShaderPackSource& source, const ShaderPackProperties& properties, QString& error)
	{
		QHash<QString, QString> textureProperties = properties.GetProperties("texture.");
		QStringList keys = textureProperties.keys();
		keys.sort();
		for (const QString& key : keys)
		{
			QString samplerName;
			QString programStage = "global";
			if (key == "texture.noise")
			{
				samplerName = "noisetex";
			}
			else
			{
				programStage = key.section('.', 1, 1);
				if (programStage != "gbuffers" && programStage != "shadow" && programStage != "deferred" && programStage != "composite")
				{
					continue;
				}
				// Numeric suffixes permit multiple texture targets on one logical unit.
				samplerName = key.section('.', 2, 2);
			}
			QString specification = textureProperties.value(key);
			if (specification.contains(':'))
			{
				// Native Minecraft resources are resolved against captured atlas/material textures per frame.
				int attachmentIndex = ShaderPackRouting::FindAttachment(samplerName);
				QString canonicalName = attachmentIndex >= 0 ? "colortex" + QString::number(attachmentIndex) : samplerName;
				nativeResourceBindings.insert(programStage + "|" + canonicalName, specification);
				continue;
			}
			QSharedPointer<ShaderPackTexture> texture(new ShaderPackTexture());
			if (!texture->Load(source, specification, error))
			{
				error = key + ": " + error;
				return false;
			}
			int attachmentIndex = ShaderPackRouting::FindAttachment(samplerName);
			QString canonicalName = attachmentIndex >= 0 ? "colortex" + QString::number(attachmentIndex) : samplerName;
			QString bindingKey = programStage + "|" + canonicalName + ":" + QString::number(texture->target);
			customTextures.insert(bindingKey, texture);
		}
		QString noiseBinding = "global|noisetex:" + QString::number(GL_TEXTURE_2D);
		if (!customTextures.contains(noiseBinding))
		{
			QSharedPointer<ShaderPackTexture> noise(new ShaderPackTexture());
			if (!noise->GenerateNoise(noiseResolution, error))
			{
				return false;
			}
			customTextures.insert(noiseBinding, noise);
			hasGeneratedNoise = true;
		}
		return true;
	}

	const ShaderPackTexture* ShaderPackRenderer::FindCustomTexture(const QString& samplerName, const QString& samplerType,
		const QString& programStage) const
	{
		int attachmentIndex = ShaderPackRouting::FindAttachment(samplerName);
		QString canonicalName = attachmentIndex >= 0 ? "colortex" + QString::number(attachmentIndex) : samplerName;
		for (auto texture = customTextures.constBegin(); texture != customTextures.constEnd(); ++texture)
		{
			bool hasStageBinding = texture.key().startsWith(programStage + "|" + canonicalName + ":");
			bool hasGlobalBinding = texture.key().startsWith("global|" + canonicalName + ":");
			if (!hasStageBinding && !hasGlobalBinding)
			{
				continue;
			}
			const ShaderPackTexture* candidate = texture.value().data();
			if (candidate->target == GL_TEXTURE_2D && replacedCustomAttachments.contains(attachmentIndex))
			{
				continue;
			}
			if (candidate->target == ShaderPackTexture::SamplerTarget(samplerType))
			{
				return candidate;
			}
		}
		return nullptr;
	}

	void ShaderPackRenderer::UpdateNativeResourceTextures(const QVector<ShaderPackGeometryDraw>* geometry,
		const QString& programStage)
	{
		QVector<ShaderPackGeometryDraw> capturedGeometry;
		if (geometry)
		{
			capturedGeometry = *geometry;
		}
		else if (currentScene)
		{
			capturedGeometry = currentScene->geometry;
		}
		const ShaderPackGeometryDraw* sourceDraw = nullptr;
		for (const ShaderPackGeometryDraw& draw : capturedGeometry)
		{
			if (draw.albedoTexture || draw.normalMap.texture || draw.specularMap.texture)
			{
				sourceDraw = &draw;
				break;
			}
		}
		for (auto binding = nativeResourceBindings.constBegin(); binding != nativeResourceBindings.constEnd(); binding++)
		{
			if (!binding.key().startsWith(programStage + "|") && !binding.key().startsWith("global|"))
			{
				continue;
			}
			QString samplerName = binding.key().section('|', 1);
			QString objectKey = programStage + "|" + samplerName + ":" + QString::number(GL_TEXTURE_2D);
			customTextures.remove(objectKey);
			GLuint textureId = 0;
			QString resourcePath = binding.value();
			if (sourceDraw && resourcePath.endsWith("textures/atlas/blocks.png"))
			{
				textureId = sourceDraw->albedoTexture;
			}
			else if (sourceDraw && resourcePath.endsWith("textures/atlas/blocks_n.png"))
			{
				textureId = sourceDraw->normalMap.texture;
			}
			else if (sourceDraw && resourcePath.endsWith("textures/atlas/blocks_s.png"))
			{
				textureId = sourceDraw->specularMap.texture;
			}
			if (!textureId)
			{
				QString unavailableEntry = objectKey + "=" + resourcePath;
				if (!unavailableCustomResources.contains(unavailableEntry))
				{
					unavailableCustomResources.append(unavailableEntry);
				}
				continue;
			}
			QSharedPointer<ShaderPackTexture> nativeTexture(new ShaderPackTexture());
			nativeTexture->textureId = textureId;
			nativeTexture->target = GL_TEXTURE_2D;
			nativeTexture->ownsTexture = false;
			customTextures.insert(objectKey, nativeTexture);
		}
	}
#endif

	ShaderPackEnvironment ShaderPackRenderer::GetShaderEnvironment() const
	{
		ShaderPackEnvironment environment = currentScene ? currentScene->environment : ShaderPackEnvironment();
		if (currentScene && currentScene->isEyeInsideSceneryWater)
		{
			environment.isEyeUnderwater = true;
		}
		if (shadowShader)
		{
			// Legacy packs reconstruct this same path from worldTime and sunPathRotation inside their shaders.
			environment.sunDirection = environment.GetCelestialDirection(packSunPathRotation);
		}
		return environment;
	}

	void ShaderPackRenderer::EvaluateCustomUniforms(QSize size, ShaderPackUniforms::SmoothHistory& trialHistory)
	{
		ShaderPackUniforms::Values inputs;
		// Adds an explicitly available scalar input without manufacturing missing biome/material values.
		auto addScalar = [&inputs](const QString& name, double value)
		{
			inputs.insert(name, {"float", {value}});
		};
		addScalar("viewWidth", size.width());
		addScalar("viewHeight", size.height());
		addScalar("aspectRatio", static_cast<double>(size.width()) / std::max(1, size.height()));
		ShaderPackEnvironment environment = GetShaderEnvironment();
		ShaderPackCamera camera = currentScene ? currentScene->camera : ShaderPackCamera();
		QVector3D sunPosition = environment.GetSunPosition(camera);
		QVector3D upPosition = environment.GetUpPosition(camera);
		// Adds a vector under the same component convention consumed by custom expressions.
		auto addVector = [&inputs](const QString& name, const QVector3D& value)
		{
			inputs.insert(name, {"vec3", {value.x(), value.y(), value.z()}});
		};
		addScalar("frameTimeCounter", environment.animationSeconds);
		addScalar("worldTime", std::floor(environment.GetWorldTime()));
		addScalar("sunAngle", environment.sunAngle);
		addScalar("worldDay", 0.0);
		addScalar("eyeAltitude", camera.position.y());
		addScalar("blindness", 0.0);
		// Native model lightmaps currently expose full skylight; keep the camera brightness contract consistent.
		inputs.insert("eyeBrightness", {"vec2", {0.0, 240.0}});
		inputs.insert("eyeBrightnessSmooth", {"vec2", {0.0, 240.0}});
		addScalar("rainStrength", environment.rainStrength);
		addScalar("thunderStrength", environment.thunderStrength);
		addScalar("wetness", environment.rainStrength);
		addScalar("isEyeInWater", environment.isEyeUnderwater ? 1.0 : 0.0);
		addVector("sunPosition", sunPosition);
		addVector("moonPosition", -sunPosition);
		addVector("upPosition", upPosition);
		addVector("skyColor", environment.skyColor);
		addVector("fogColor", environment.fogColor);
		const QMatrix4x4 shadowMatrices[] = {shadowModelView, shadowModelView.inverted(), shadowProjection, shadowProjection.inverted()};
		const QStringList shadowNames = {"shadowModelView", "shadowModelViewInverse", "shadowProjection", "shadowProjectionInverse"};
		for (int matrixIndex = 0; matrixIndex < shadowNames.size(); matrixIndex++)
		{
			for (int columnIndex = 0; columnIndex < 4; columnIndex++)
			{
				for (int rowIndex = 0; rowIndex < 4; rowIndex++)
				{
					QString name = shadowNames[matrixIndex] + "." + QString::number(columnIndex) + "." + QString::number(rowIndex);
					addScalar(name, shadowMatrices[matrixIndex](rowIndex, columnIndex));
				}
			}
		}
		double frameSeconds = 1.0 / 60.0;
		if (currentScene && currentScene->isValid)
		{
			const ShaderPackCamera& camera = currentScene->camera;
			const ShaderPackCamera& previousCamera = currentScene->GetPreviousCamera();
			inputs.insert("cameraPosition", {"vec3", {camera.position.x(), camera.position.y(), camera.position.z()}});
			inputs.insert("previousCameraPosition", {"vec3", {previousCamera.position.x(), previousCamera.position.y(), previousCamera.position.z()}});
			addScalar("near", camera.nearDistance);
			addScalar("far", camera.farDistance);
			addScalar("frameCounter", static_cast<double>(currentScene->frameIndex % 2147483647));
			frameSeconds = currentScene->GetFrameTime(activeFrameMilliseconds);
			const QMatrix4x4 matrices[] = {camera.modelView, camera.modelView.inverted(), camera.projection,
				camera.projection.inverted(), previousCamera.modelView, previousCamera.projection};
			const QStringList matrixNames = {"gbufferModelView", "gbufferModelViewInverse", "gbufferProjection",
				"gbufferProjectionInverse", "gbufferPreviousModelView", "gbufferPreviousProjection"};
			for (int matrixIndex = 0; matrixIndex < matrixNames.size(); matrixIndex++)
			{
				for (int columnIndex = 0; columnIndex < 4; columnIndex++)
				{
					for (int rowIndex = 0; rowIndex < 4; rowIndex++)
					{
						QString name = matrixNames[matrixIndex] + "." + QString::number(columnIndex) + "." + QString::number(rowIndex);
						addScalar(name, matrices[matrixIndex](rowIndex, columnIndex));
					}
				}
			}
		}
		addScalar("frameTime", frameSeconds);
		customUniformValues = customUniforms.Evaluate(inputs, trialHistory, frameSeconds, unavailableCustomUniforms);
	}

	void ShaderPackRenderer::SubmitFrameUniforms(Shader* shader)
	{
		ShaderPackEnvironment environment = GetShaderEnvironment();
		ShaderPackCamera camera = currentScene ? currentScene->camera : ShaderPackCamera();
		QVector3D sunPosition = environment.GetSunPosition(camera);
		QVector3D upPosition = environment.GetUpPosition(camera);
		QSize sceneSize = currentScene && currentScene->isValid ? currentScene->captureSize : GFX->surface->size;
		shader->SubmitFloat(shader->GetUniformIndex("viewWidth"), static_cast<float>(sceneSize.width()));
		shader->SubmitFloat(shader->GetUniformIndex("viewHeight"), static_cast<float>(sceneSize.height()));
		shader->SubmitFloat(shader->GetUniformIndex("aspectRatio"),
			static_cast<float>(sceneSize.width()) / std::max(1, sceneSize.height()));
		shader->SubmitFloat(shader->GetUniformIndex("frameTimeCounter"),
			static_cast<float>(environment.animationSeconds));
		shader->SubmitInt(shader->GetUniformIndex("worldTime"), static_cast<int>(environment.GetWorldTime()));
		shader->SubmitFloat(shader->GetUniformIndex("timeAngle"), environment.GetWorldTime() / 24000.0f);
		shader->SubmitVec3(shader->GetUniformIndex("sunPosition"), sunPosition.x(), sunPosition.y(), sunPosition.z());
		shader->SubmitVec3(shader->GetUniformIndex("moonPosition"), -sunPosition.x(), -sunPosition.y(), -sunPosition.z());
		shader->SubmitVec3(shader->GetUniformIndex("upPosition"), upPosition.x(), upPosition.y(), upPosition.z());
		shader->SubmitVec3(shader->GetUniformIndex("skyColor"), environment.skyColor.x(), environment.skyColor.y(), environment.skyColor.z());
		shader->SubmitVec3(shader->GetUniformIndex("fogColor"), environment.fogColor.x(), environment.fogColor.y(), environment.fogColor.z());
		shader->SubmitVec4(shader->GetUniformIndex("miPackFogColor"), environment.fogColor.x(), environment.fogColor.y(), environment.fogColor.z(), 1.0f);
		shader->SubmitInt(shader->GetUniformIndex("worldDay"), 0);
		shader->SubmitFloat(shader->GetUniformIndex("eyeAltitude"), camera.position.y());
		shader->SubmitFloat(shader->GetUniformIndex("blindness"), 0.0f);
		for (const QString& name : {QString("eyeBrightness"), QString("eyeBrightnessSmooth")})
		{
			IntType index = shader->GetUniformIndex(name);
			if (index < 0)
			{
				continue;
			}
			const Shader::UniformState& uniform = shader->uniforms[index];
			if (uniform.typeName == "ivec2")
			{
				GFX->glUniform2i(uniform.glLocation, 0, 240);
			}
			else
			{
				shader->SubmitVec2(index, 0.0f, 240.0f);
			}
		}
		shader->SubmitFloat(shader->GetUniformIndex("cloudHeight"), 192.0f);
		shader->SubmitInt(shader->GetUniformIndex("moonPhase"), 0);
		int renderStage = 0;
		if (shader == skyShader)
		{
			renderStage = 1;
		}
		else if (shader == waterShader)
		{
			renderStage = 17;
		}
		else if (shader == geometryShader || shader == shadowShader)
		{
			renderStage = 8;
		}
		shader->SubmitInt(shader->GetUniformIndex("renderStage"), renderStage);
		shader->SubmitFloat(shader->GetUniformIndex("rainStrength"), environment.rainStrength);
		shader->SubmitFloat(shader->GetUniformIndex("thunderStrength"), environment.thunderStrength);
		shader->SubmitFloat(shader->GetUniformIndex("wetness"), environment.rainStrength);
		shader->SubmitFloat(shader->GetUniformIndex("sunAngle"), environment.sunAngle);
		shader->SubmitFloat(shader->GetUniformIndex("shadowAngle"), std::fmod(environment.sunAngle, 0.5f));
		QVector3D shadowPosition = environment.sunDirection.y() >= 0.0f ? sunPosition : -sunPosition;
		shader->SubmitVec3(shader->GetUniformIndex("shadowLightPosition"), shadowPosition.x(), shadowPosition.y(), shadowPosition.z());
		const QMatrix4x4& stageShadowView = shader == shadowShader ? shadowCasterModelView : shadowModelView;
		shader->SubmitMat4(shader->GetUniformIndex("shadowModelView"), ToEngineMatrix(stageShadowView));
		shader->SubmitMat4(shader->GetUniformIndex("shadowModelViewInverse"), ToEngineMatrix(stageShadowView.inverted()));
		shader->SubmitMat4(shader->GetUniformIndex("shadowProjection"), ToEngineMatrix(shadowProjection));
		shader->SubmitMat4(shader->GetUniformIndex("shadowProjectionInverse"), ToEngineMatrix(shadowProjection.inverted()));
		// OptiFine passes 1 when the camera is inside water and 0 in air.
		shader->SubmitInt(shader->GetUniformIndex("isEyeInWater"), environment.isEyeUnderwater ? 1 : 0);
		shader->SubmitFloat(shader->GetUniformIndex("alphaTestRef"), alphaTestReferences.value(shader, 0.0f));
		shader->SubmitInt(shader->GetUniformIndex("fogMode"), 0);
		SubmitSceneUniforms(shader);
		shader->SubmitFloat(shader->GetUniformIndex("miPackFogStart"), environment.fogStart);
		shader->SubmitFloat(shader->GetUniformIndex("miPackFogEnd"), environment.fogEnd);
		float fogRange = std::max(0.001f, environment.fogEnd - environment.fogStart);
		shader->SubmitFloat(shader->GetUniformIndex("miPackFogScale"), 1.0f / fogRange);
		shader->SubmitFloat(shader->GetUniformIndex("miPackFogDensity"), 0.0f);

		for (auto uniform = customUniformValues.constBegin(); uniform != customUniformValues.constEnd(); ++uniform)
		{
			IntType index = shader->GetUniformIndex(uniform.key());
			const ShaderPackUniforms::Value& value = uniform.value();
			const QVector<double>& components = value.components;
			if (value.type == "int" || value.type == "bool")
			{
				shader->SubmitInt(index, static_cast<int>(components[0]));
			}
			else if (components.size() == 1)
			{
				shader->SubmitFloat(index, static_cast<float>(components[0]));
			}
			else if (components.size() == 2)
			{
				shader->SubmitVec2(index, static_cast<float>(components[0]), static_cast<float>(components[1]));
			}
			else if (components.size() == 3)
			{
				shader->SubmitVec3(index, static_cast<float>(components[0]), static_cast<float>(components[1]), static_cast<float>(components[2]));
			}
			else if (components.size() == 4)
			{
				shader->SubmitVec4(index, static_cast<float>(components[0]), static_cast<float>(components[1]),
					static_cast<float>(components[2]), static_cast<float>(components[3]));
			}
		}

	}

	BoolType ShaderPackRenderer::ClearColorSurface(Surface* surface, const QVector4D& color)
	{
#if API_OPENGL
		for (int channelIndex = 0; channelIndex < 4; channelIndex++)
		{
			if (!std::isfinite(color[channelIndex]))
			{
				lastRenderError = "A shader-pack attachment has a nonfinite clear color.";
				return false;
			}
		}
		GLint previousFramebuffer = 0;
		GLboolean previousMask[4] = {};
		GFX->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
		GFX->glGetBooleanv(GL_COLOR_WRITEMASK, previousMask);
		GLboolean hasScissor = GFX->glIsEnabled(GL_SCISSOR_TEST);
		GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, surface->frameBuffer->glFboId);
		GFX->glDisable(GL_SCISSOR_TEST);
		GFX->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		GLenum drawBuffer = GL_COLOR_ATTACHMENT0;
		GFX->glDrawBuffers(1, &drawBuffer);
		bool hasCompleteFramebuffer = GFX->glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		if (hasCompleteFramebuffer)
		{
			FrameBuffer* framebuffer = surface->frameBuffer;
			if (framebuffer->glColorPixelFormat == GL_RGBA_INTEGER)
			{
				if (framebuffer->glColorPixelType == GL_UNSIGNED_INT)
				{
					GLuint clearValue[4] = {};
					for (int channelIndex = 0; channelIndex < 4; channelIndex++)
					{
						double component = color[channelIndex];
						double bounded = std::clamp(component, 0.0, static_cast<double>(std::numeric_limits<GLuint>::max()));
						clearValue[channelIndex] = static_cast<GLuint>(bounded);
					}
					GFX->glClearBufferuiv(GL_COLOR, 0, clearValue);
				}
				else
				{
					GLint clearValue[4] = {};
					for (int channelIndex = 0; channelIndex < 4; channelIndex++)
					{
						double component = color[channelIndex];
						double bounded = std::clamp(component, static_cast<double>(std::numeric_limits<GLint>::min()),
							static_cast<double>(std::numeric_limits<GLint>::max()));
						clearValue[channelIndex] = static_cast<GLint>(bounded);
					}
					GFX->glClearBufferiv(GL_COLOR, 0, clearValue);
				}
			}
			else
			{
				const GLfloat clearValue[4] = {color.x(), color.y(), color.z(), color.w()};
				GFX->glClearBufferfv(GL_COLOR, 0, clearValue);
			}
		}
		GFX->glColorMask(previousMask[0], previousMask[1], previousMask[2], previousMask[3]);
		if (hasScissor)
		{
			GFX->glEnable(GL_SCISSOR_TEST);
		}
		GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousFramebuffer);
		return hasCompleteFramebuffer;
#else
		Q_UNUSED(surface);
		Q_UNUSED(color);
		return false;
#endif
	}

#if API_OPENGL
	bool ShaderPackRenderer::DispatchComputeStage(Shader* shader, const QVector<Surface*>& colorBuffers)
	{
		QOpenGLFunctions_4_3_Core* functions = Shader::gl43Core;
		if (!functions)
		{
			lastRenderError = "Compute image binding requires OpenGL 4.3.";
			return false;
		}
		struct ImageBinding
		{
			IntType uniformIndex;
			GLuint texture;
			GLenum format;
			GLint previousTexture = 0;
			GLint previousLevel = 0;
			GLint previousLayered = 0;
			GLint previousLayer = 0;
			GLint previousAccess = GL_READ_ONLY;
			GLint previousFormat = GL_R8;
		};
		QVector<ImageBinding> images;
		for (auto uniform = shader->uniforms.constBegin(); uniform != shader->uniforms.constEnd(); ++uniform)
		{
			const QString& type = uniform.value().typeName;
			if (!type.contains("image"))
			{
				continue;
			}
			QRegularExpression imageName("^colorimg([0-9]+)$");
			QRegularExpressionMatch match = imageName.match(uniform.value().name);
			int attachment = match.hasMatch() ? match.captured(1).toInt() : -1;
			if (attachment < 0 || attachment >= colorBuffers.size() || uniform.value().arrayMaxSize > 1)
			{
				lastRenderError = shader->name + ": unsupported custom image or image array " + uniform.value().name;
				return false;
			}
			FrameBuffer* framebuffer = colorBuffers[attachment]->frameBuffer;
			bool isInteger = framebuffer->glColorPixelFormat == GL_RGBA_INTEGER;
			bool isUnsigned = isInteger && framebuffer->glColorPixelType == GL_UNSIGNED_INT;
			bool needsInteger = type != "image2D";
			bool needsUnsigned = type == "uimage2D";
			if (isInteger != needsInteger || (isInteger && isUnsigned != needsUnsigned))
			{
				lastRenderError = shader->name + ": incompatible numeric storage for " + uniform.value().name;
				return false;
			}
			ImageBinding binding;
			binding.uniformIndex = uniform.key();
			binding.texture = static_cast<GLuint>(framebuffer->GetColorTexId());
			binding.format = framebuffer->glColorInternalFormat;
			images.append(binding);
		}
		GLint maximumImages = 0;
		GFX->glGetIntegerv(GL_MAX_IMAGE_UNITS, &maximumImages);
		if (images.size() > maximumImages)
		{
			lastRenderError = shader->name + ": compute images exceed the available image units.";
			return false;
		}
		for (int imageIndex = 0; imageIndex < images.size(); imageIndex++)
		{
			ImageBinding& binding = images[imageIndex];
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_NAME, imageIndex, &binding.previousTexture);
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_LEVEL, imageIndex, &binding.previousLevel);
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_LAYERED, imageIndex, &binding.previousLayered);
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_LAYER, imageIndex, &binding.previousLayer);
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_ACCESS, imageIndex, &binding.previousAccess);
			functions->glGetIntegeri_v(GL_IMAGE_BINDING_FORMAT, imageIndex, &binding.previousFormat);
			functions->glBindImageTexture(imageIndex, binding.texture, 0, GL_FALSE, 0, GL_READ_WRITE, binding.format);
			shader->SubmitInt(binding.uniformIndex, imageIndex);
		}
		QSize sceneSize = currentScene && currentScene->isValid ? currentScene->captureSize : GFX->surface->size;
		bool hasDispatched = shader->DispatchCompute(sceneSize, lastRenderError);
		for (int imageIndex = 0; imageIndex < images.size(); imageIndex++)
		{
			const ImageBinding& binding = images[imageIndex];
			functions->glBindImageTexture(imageIndex, binding.previousTexture, binding.previousLevel,
				static_cast<GLboolean>(binding.previousLayered), binding.previousLayer, binding.previousAccess, binding.previousFormat);
		}
		return hasDispatched;
	}

	void ShaderPackRenderer::UpdateShadowMatrices()
	{
		ShaderPackEnvironment environment = GetShaderEnvironment();
		QVector3D lightDirection = environment.sunDirection;
		if (lightDirection.y() < 0.0f)
		{
			lightDirection = -lightDirection;
		}
		QVector3D up(0.0f, 1.0f, 0.0f);
		if (std::abs(QVector3D::dotProduct(lightDirection, up)) > 0.99f)
		{
			up = QVector3D(0.0f, 0.0f, 1.0f);
		}
		shadowModelView.setToIdentity();
		// OptiFine translates the shadow camera by 100 blocks and uses fixed .05..256 depth clipping.
		// The shadow volume is a world-space cache. Never use the editor eye as its fallback
		// origin, otherwise a camera orbit moves the entire shadow map over the scene.
		shadowOrigin = QVector3D();
		Bounds nativeBounds;
		VecType fallbackCenter(0.0, 0.0, 0.0);
		int fallbackCenterCount = 0;
		if (currentScene)
		{
			for (const ShaderPackGeometryDraw& draw : currentScene->geometry)
			{
				if (!draw.hasBounds)
				{
					continue;
				}
				Bounds worldBounds;
				Bounds localBounds(VecType(draw.boundsMinimum.x(), draw.boundsMinimum.y(), draw.boundsMinimum.z()),
					VecType(draw.boundsMaximum.x(), draw.boundsMaximum.y(), draw.boundsMaximum.z()));
				worldBounds.AddBounds(localBounds, ToEngineMatrix(draw.model));
				VecType extent = worldBounds.maxPoint - worldBounds.minPoint;
				double maximumExtent = std::max({extent.x, extent.y, extent.z});
				if (std::isfinite(worldBounds.minPoint.x) && std::isfinite(worldBounds.minPoint.y) &&
					std::isfinite(worldBounds.minPoint.z) && std::isfinite(worldBounds.maxPoint.x) &&
					std::isfinite(worldBounds.maxPoint.y) && std::isfinite(worldBounds.maxPoint.z))
				{
					fallbackCenter += (worldBounds.minPoint + worldBounds.maxPoint) * 0.5;
					fallbackCenterCount++;
				}
				// Exclude the editor's effectively infinite ground/sky from the finite scene shadow focus.
				if (maximumExtent <= shadowDistance * currentScene->nativeUnitsPerBlock * 2.0)
				{
					nativeBounds.AddBounds(worldBounds);
				}
			}
			if (!nativeBounds.empty)
			{
				VecType center = (nativeBounds.minPoint + nativeBounds.maxPoint) * 0.5;
				QVector3D blockCenter(center.x, center.y, center.z);
				if (currentScene->isNativeZUp)
				{
					blockCenter = QVector3D(center.x, center.z, -center.y);
				}
				blockCenter /= currentScene->nativeUnitsPerBlock;
				shadowOrigin = blockCenter;
			}
			else if (fallbackCenterCount > 0)
			{
				VecType center = fallbackCenter / static_cast<double>(fallbackCenterCount);
				QVector3D blockCenter(center.x, center.y, center.z);
				if (currentScene->isNativeZUp)
				{
					blockCenter = QVector3D(center.x, center.z, -center.y);
				}
				shadowOrigin = blockCenter / currentScene->nativeUnitsPerBlock;
			}
		}
		// An editor camera can orbit hundreds of blocks away; center on captured scene geometry rather than empty camera space.
		shadowCasterModelView.setToIdentity();
		shadowCasterModelView.lookAt(lightDirection * 100.0f, QVector3D(), up);
		shadowModelView = shadowCasterModelView;
		if (currentScene)
		{
			shadowModelView.translate(currentScene->camera.position - shadowOrigin);
		}
		shadowProjection.setToIdentity();
		shadowProjection.ortho(-shadowDistance, shadowDistance, -shadowDistance, shadowDistance, 0.05f, 256.0f);
	}

	bool ShaderPackRenderer::RenderShadows(Surface* source, ColorTarget& target, const QVector<Surface*>& sceneColorInputs)
	{
		if (!shadowShader || !currentScene || currentScene->geometry.isEmpty())
		{
			return true;
		}
		if (target.shadowColors.isEmpty())
		{
			for (int attachmentIndex = 0; attachmentIndex < ShaderPackRouting::AttachmentCount; attachmentIndex++)
			{
				target.shadowColors.append(nullptr);
			}
		}
		QSet<int> requiredColors = {0, 1};
		for (int attachmentIndex : shadowShader->packOutputAttachments)
		{
			if (attachmentIndex >= 0)
			{
				requiredColors.insert(attachmentIndex);
			}
		}
		for (int attachmentIndex : requiredColors)
		{
			Surface*& surface = target.shadowColors[attachmentIndex];
			if (!surface)
			{
				surface = new Surface({}, false, true);
				ShaderPackGL::ColorFormat format;
				// OptiFine shadow color storage defaults to normalized RGBA8, unlike the scene diagnostic fallback.
				ShaderPackGL::FindColorFormat("RGBA8", format);
				if (shadowColorFormats.contains(attachmentIndex))
				{
					format = shadowColorFormats.value(attachmentIndex);
				}
				surface->frameBuffer->SetColorStorage(format.internalFormat, format.pixelFormat, format.pixelType);
			}
			surface->Resize(QSize(shadowResolution, shadowResolution));
			if (!ClearColorSurface(surface, QVector4D(1.0f, 1.0f, 1.0f, 1.0f)))
			{
				return false;
			}
		}
		if (!RenderGeometry(source, target, target.shadowColors, true, &sceneColorInputs))
		{
			return false;
		}
		activeShadowTarget = &target;
		return true;
	}

	// Inputs are the native source and active target banks; returns whether the pack sky was rendered successfully.
	bool ShaderPackRenderer::RenderSky(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers)
	{
		if (!skyShader || !currentScene)
		{
			return true;
		}
		if (skyGeometry.isEmpty())
		{
			const int latitudeCount = 16;
			const int longitudeCount = 32;
			const double pi = 3.14159265358979323846;
			Mesh<Vertex> sphere;
			sphere.numVertices = latitudeCount * longitudeCount * 6;
			sphere.numIndices = sphere.numVertices;
			sphere.vertexData.Alloc(sphere.numVertices);
			sphere.indexData.Alloc(sphere.numIndices);
			const QPoint corners[] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
			int vertexIndex = 0;
			for (int latitudeIndex = 0; latitudeIndex < latitudeCount; latitudeIndex++)
			{
				for (int longitudeIndex = 0; longitudeIndex < longitudeCount; longitudeIndex++)
				{
					for (const QPoint& corner : corners)
					{
						double longitude = static_cast<double>(longitudeIndex + corner.x()) / longitudeCount;
						double latitude = static_cast<double>(latitudeIndex + corner.y()) / latitudeCount;
						double azimuth = longitude * pi * 2.0;
						double elevation = (latitude - 0.5) * pi;
						double horizontalRadius = std::cos(elevation);
						QVector3D position(horizontalRadius * std::cos(azimuth), horizontalRadius * std::sin(azimuth), std::sin(elevation));
						Vertex vertex(position.x(), position.y(), position.z(), -position.x(), -position.y(), -position.z(),
							GFX->QColorToInt(QColor(Qt::white)), 1.0, longitude, latitude, false, false, 0.0, false);
						vertex.SetTangent(-std::sin(azimuth), std::cos(azimuth), 0.0);
						sphere.vertexData[vertexIndex] = vertex;
						sphere.indexData[vertexIndex] = static_cast<uint32_t>(vertexIndex);
						vertexIndex++;
					}
				}
			}
			sphere.CreateBuffers();
			ShaderPackGeometryDraw draw;
			draw.vertices = *sphere.glVertexBuffer;
			draw.indices = *sphere.glIndexBuffer;
			draw.indexCount = sphere.numIndices;
			skyGeometry.append(draw);
		}
		ShaderPackGeometryDraw& draw = skyGeometry[0];
		QVector3D nativeCamera = currentScene->camera.position * currentScene->nativeUnitsPerBlock;
		if (currentScene->isNativeZUp)
		{
			nativeCamera = QVector3D(nativeCamera.x(), -nativeCamera.z(), nativeCamera.y());
		}
		draw.model.setToIdentity();
		draw.model.translate(nativeCamera);
		// Keep the sphere close enough to avoid precision loss with the editor's very distant far plane.
		float blockRadius = std::min(128.0f, currentScene->camera.farDistance * 0.5f);
		float nativeRadius = blockRadius * currentScene->nativeUnitsPerBlock;
		draw.model.scale(nativeRadius);
		return RenderGeometry(source, target, colorBuffers, false, nullptr, false, true);
	}

	bool ShaderPackRenderer::RenderWater(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers, ShaderPackAttachmentState& state)
	{
		if (!waterShader || !currentScene)
		{
			return true;
		}
		bool hasWater = false;
		for (const ShaderPackGeometryDraw& draw : currentScene->geometry)
		{
			hasWater = hasWater || draw.isWater;
		}
		if (!hasWater)
		{
			return true;
		}
		QVector<Surface*> outputs = colorBuffers;
		GLint previousRead = 0;
		GLint previousDraw = 0;
		GFX->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousRead);
		GFX->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDraw);
		GLboolean hasScissor = GFX->glIsEnabled(GL_SCISSOR_TEST);
		GFX->glDisable(GL_SCISSOR_TEST);
		for (int attachmentIndex : waterShader->packOutputAttachments)
		{
			if (attachmentIndex < 0)
			{
				continue;
			}
			Surface* input = colorBuffers[attachmentIndex];
			Surface* output = target.banks[state.GetWriteBank(attachmentIndex)][attachmentIndex];
			GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, input->frameBuffer->glFboId);
			GFX->glReadBuffer(GL_COLOR_ATTACHMENT0);
			GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, output->frameBuffer->glFboId);
			GLenum drawBuffer = GL_COLOR_ATTACHMENT0;
			GFX->glDrawBuffers(1, &drawBuffer);
			GFX->glBlitFramebuffer(0, 0, input->size.width(), input->size.height(), 0, 0,
				output->size.width(), output->size.height(), GL_COLOR_BUFFER_BIT, GL_NEAREST);
			outputs[attachmentIndex] = output;
		}
		GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, previousRead);
		GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDraw);
		if (hasScissor)
		{
			GFX->glEnable(GL_SCISSOR_TEST);
		}
		if (!RenderGeometry(source, target, outputs, false, &colorBuffers, true))
		{
			return false;
		}
		state.CommitWrites(waterShader->packOutputAttachments);
		for (int attachmentIndex : waterShader->packOutputAttachments)
		{
			if (attachmentIndex >= 0)
			{
				colorBuffers[attachmentIndex] = outputs[attachmentIndex];
			}
		}
		return true;
	}

	bool ShaderPackRenderer::RenderGeometry(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers, bool isShadow,
		const QVector<Surface*>* sceneColorInputs, bool isWater, bool isSky)
	{
		Shader* selectedShader = isShadow ? shadowShader : geometryShader;
		if (isWater)
		{
			selectedShader = waterShader;
		}
		if (isSky)
		{
			selectedShader = skyShader;
		}
		if (!selectedShader || !currentScene || (!isSky && currentScene->geometry.isEmpty()))
		{
			return true;
		}
		Surface* previousTarget = GFX->surface;
		const QVector<int>& attachments = selectedShader->packOutputAttachments;
		QVector<Surface*> outputs;
		QVector<GLenum> drawBuffers;
		for (int attachmentIndex : attachments)
		{
			Surface* disabledOutput = isShadow ? colorBuffers[0] : clearSurface;
			Surface* output = attachmentIndex >= 0 ? colorBuffers[attachmentIndex] : disabledOutput;
			outputs.append(output);
			GLenum buffer = attachmentIndex >= 0 ? GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(drawBuffers.size()) : GL_NONE;
			drawBuffers.append(buffer);
		}
		if (outputs.isEmpty())
		{
			lastRenderError = "The geometry program has no color output routing.";
			return false;
		}
		for (const StringType& name : selectedShader->samplerNameMap.keys())
		{
			QString sampler = name.QStr();
			if (sampler == "miPackTexture" || sampler == "texture")
			{
				continue;
			}
			int attachmentIndex = ShaderPackRouting::FindAttachment(sampler);
			QString type = selectedShader->uniforms[selectedShader->GetUniformIndex(name)].typeName;
			QString programStage = isShadow ? "shadow" : "gbuffers";
			if (!isShadow && !isWater && attachmentIndex >= 0 && attachments.contains(attachmentIndex) && !FindCustomTexture(sampler, type, programStage))
			{
				lastRenderError = "Geometry feedback requires a separate input bank for " + sampler + ".";
				return false;
			}
		}
		GFX->SubmitBatch();
		GFX->ResetMRT();
		previousTarget->EndUse();
		GFX->surface = outputs[0];
		bool hasTarget = outputs[0]->BeginUse();
		GLuint* selectedDepthTexture = isShadow ? &target.shadowDepthTexture : &target.geometryDepthTexture;
		QSize* selectedDepthSize = isShadow ? &target.shadowDepthSize : &target.geometryDepthSize;
		if (isWater)
		{
			selectedDepthTexture = &target.waterDepthTexture;
			selectedDepthSize = &target.waterDepthSize;
		}
		GLuint& depthTexture = *selectedDepthTexture;
		QSize& depthSize = *selectedDepthSize;
		QSize requiredSize = isShadow ? QSize(shadowResolution, shadowResolution) : previousTarget->size;
		if (!depthTexture)
		{
			GFX->glGenTextures(1, &depthTexture);
		}
		if (depthSize != requiredSize)
		{
			GLint previousTexture = 0;
			GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
			GFX->glBindTexture(GL_TEXTURE_2D, depthTexture);
			GFX->glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, requiredSize.width(),
				requiredSize.height(), 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			GFX->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
			GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);
			depthSize = requiredSize;
		}
		GFX->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTexture, 0);
		for (int outputIndex = 1; outputIndex < outputs.size(); outputIndex++)
		{
			if (attachments[outputIndex] >= 0)
			{
				GFX->SetMRTIndex(outputIndex, outputs[outputIndex]->frameBuffer);
			}
		}
		GFX->glDrawBuffers(drawBuffers.size(), drawBuffers.constData());
		hasTarget = hasTarget && GFX->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
		bool hasRendered = false;
		if (hasTarget)
		{
			GLboolean previousMask = GL_FALSE;
			GLdouble previousClear = 1.0;
			GLboolean hasScissor = GFX->glIsEnabled(GL_SCISSOR_TEST);
			GFX->glGetBooleanv(GL_DEPTH_WRITEMASK, &previousMask);
			GFX->glGetDoublev(GL_DEPTH_CLEAR_VALUE, &previousClear);
			GFX->glDisable(GL_SCISSOR_TEST);
			GFX->glDepthMask(GL_TRUE);
			GFX->glClearDepth(1.0);
			GFX->glClear(GL_DEPTH_BUFFER_BIT);
			if (isWater && target.geometryDepthTexture)
			{
				// Attach the opaque depth to a temporary read FBO and copy it before drawing water over it.
				GLint previousRead = 0;
				GFX->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousRead);
				GLuint opaqueFramebuffer = 0;
				GFX->glGenFramebuffers(1, &opaqueFramebuffer);
				GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, opaqueFramebuffer);
				GFX->glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, target.geometryDepthTexture, 0);
				GFX->glReadBuffer(GL_NONE);
				GFX->glBlitFramebuffer(0, 0, requiredSize.width(), requiredSize.height(), 0, 0,
					requiredSize.width(), requiredSize.height(), GL_DEPTH_BUFFER_BIT, GL_NEAREST);
				GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, previousRead);
				GFX->glDeleteFramebuffers(1, &opaqueFramebuffer);
			}
			GFX->glDepthMask(previousMask);
			GFX->glClearDepth(previousClear);
			if (hasScissor)
			{
				GFX->glEnable(GL_SCISSOR_TEST);
			}
			const QVector<Surface*>& inputs = sceneColorInputs ? *sceneColorInputs : colorBuffers;
			const QVector<ShaderPackGeometryDraw>& geometry = isSky ? skyGeometry : currentScene->geometry;
			hasRendered = ApplyShader(selectedShader, source, inputs, &geometry);
		}
		else
		{
			lastRenderError = "The shader-pack geometry framebuffer is incomplete.";
		}
		GFX->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
		GFX->ResetMRT();
		outputs[0]->EndUse();
		GFX->surface = previousTarget;
		bool hasRestored = previousTarget->BeginUse();
		if (!hasRendered || !hasRestored)
		{
			return false;
		}
		if (isWater)
		{
			activeWaterDepthTexture = target.waterDepthTexture;
		}
		else if (!isShadow)
		{
			activeGeometryDepthTexture = target.geometryDepthTexture;
		}
#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
		if (diagnosticObserver)
		{
			for (int outputIndex = 0; outputIndex < outputs.size(); outputIndex++)
			{
				if (attachments[outputIndex] >= 0)
				{
					QString name = selectedShader->name + "/" + QString::number(attachments[outputIndex]);
					diagnosticObserver(name, outputs[outputIndex]);
				}
			}
		}
#endif
		return true;
	}
#endif

	// Renders the pack to the current target, with native coverage when used for preview or export.
	BoolType ShaderPackRenderer::ApplyToCurrentSurface(Surface* sourceSurface, bool preservesNativeAlpha)
	{
#if API_OPENGL
		lastRenderError.clear();
		generatedMipmapTextures.clear();
		activeGeometryDepthTexture = 0;
		activeWaterDepthTexture = 0;
		activeShadowTarget = nullptr;
		renderedGeometryDrawCount = 0;
		computeDispatchCount = 0;
		if (!IsReady() || !sourceSurface || !GFX->surface || sourceSurface == GFX->surface)
		{
			return false;
		}

		Surface* finalTarget = GFX->surface;
		IntType historyTargetId = currentScene && currentScene->isValid ? currentSceneTarget : finalTarget->id;
		auto& targetEntry = colorTargets[historyTargetId];
		if (!targetEntry)
		{
			targetEntry = std::make_unique<ColorTarget>();
			for (int bankIndex = 0; bankIndex < 2; bankIndex++)
			{
				QVector<Surface*> bank;
				for (int attachmentIndex = 0; attachmentIndex < ShaderPackRouting::AttachmentCount; attachmentIndex++)
				{
					Surface* surface = new Surface({}, false, true);
					ShaderPackGL::ColorFormat format = colorFormats.value(attachmentIndex);
					surface->frameBuffer->SetColorStorage(format.internalFormat, format.pixelFormat, format.pixelType);
					bank.append(surface);
				}
				targetEntry->banks.append(bank);
			}
		}
		ColorTarget& colorTarget = *targetEntry;
		bool hasRetainedFrame = colorTarget.hasCompletedFrame && colorTarget.size == finalTarget->size;
		if (!hasRetainedFrame)
		{
			colorTarget.attachments = ShaderPackAttachmentState();
			if (currentScene && currentScene->isValid)
			{
				currentScene->ResetFrameHistory();
			}
		}
		// If any pass fails, the next attempt reinitializes both banks instead of reusing partial writes.
		colorTarget.hasCompletedFrame = false;
		colorTarget.size = finalTarget->size;
		QVector<QVector<Surface*>>& colorBufferBanks = colorTarget.banks;
		activeFrameMilliseconds = App->GetMsec();
		ShaderPackUniforms::SmoothHistory trialHistory;
		if (currentScene && currentScene->isValid)
		{
			trialHistory = currentScene->customSmoothHistory;
		}
		UpdateShadowMatrices();
		EvaluateCustomUniforms(finalTarget->size, trialHistory);
		// Restore the caller's target after either a completed pass or a failed pass.
		auto restoreTarget = [finalTarget]()
		{
			GFX->SubmitBatch();
			GFX->ResetMRT();
			GFX->surface->EndUse();
			GFX->surface = finalTarget;
			return finalTarget->BeginUse();
		};
		clearSurface->Resize(finalTarget->size);
		displaySurface->Resize(finalTarget->size);
		GFX->SubmitBatch();
		GFX->ResetMRT();
		GFX->surface->EndUse();
		GFX->surface = clearSurface;
		if (!clearSurface->BeginUse())
		{
			restoreTarget();
			return false;
		}
		GFX->ClearColor(QColor(0, 0, 0, 0));
		if (!restoreTarget())
		{
			return false;
		}

		ShaderPackAttachmentState attachmentState = colorTarget.attachments;
		QVector<Surface*> currentColorBuffers(ShaderPackRouting::AttachmentCount, clearSurface);
		QSet<int> requiredAttachments = {0};
		for (int index : colorFormats.keys())
		{
			requiredAttachments.insert(index);
		}
		for (int index : colorSizes.keys())
		{
			requiredAttachments.insert(index);
		}
		for (int index : colorClearEnabled.keys())
		{
			requiredAttachments.insert(index);
		}
		for (int index : colorClearColors.keys())
		{
			requiredAttachments.insert(index);
		}
		QVector<Shader*> inputPrograms = postShaders;
		if (geometryShader)
		{
			inputPrograms.append(geometryShader);
		}
		if (shadowShader)
		{
			inputPrograms.append(shadowShader);
		}
		if (waterShader)
		{
			inputPrograms.append(waterShader);
		}
		if (skyShader)
		{
			inputPrograms.append(skyShader);
		}
		for (const Shader* shader : inputPrograms)
		{
			for (int index : shader->packImageAttachments)
			{
				requiredAttachments.insert(index);
			}
			for (int index : shader->packOutputAttachments)
			{
				if (index >= 0)
				{
					requiredAttachments.insert(index);
				}
			}
			for (const StringType& samplerName : shader->samplerNameMap.keys())
			{
				int index = ShaderPackRouting::FindAttachment(samplerName.QStr());
				if (index >= 0)
				{
					requiredAttachments.insert(index);
				}
			}
		}
		for (const QHash<int, bool>& flips : bufferFlips)
		{
			for (int index : flips.keys())
			{
				requiredAttachments.insert(index);
			}
		}
		for (const QHash<int, bool>& flags : stageMipmapFlags)
		{
			for (int index : flags.keys())
			{
				requiredAttachments.insert(index);
			}
		}
		GLint maximumTextureSize = 0;
		GFX->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximumTextureSize);
		for (int attachmentIndex : requiredAttachments)
		{
			QSize attachmentSize = colorSizes.value(attachmentIndex).Resolve(finalTarget->size);
			if (!attachmentSize.isValid() || attachmentSize.width() > maximumTextureSize || attachmentSize.height() > maximumTextureSize)
			{
				lastRenderError = "Invalid resolved dimensions for colortex" + QString::number(attachmentIndex) + ".";
				return false;
			}
			bool hasClear = !hasRetainedFrame || colorClearEnabled.value(attachmentIndex, true);
			QVector4D defaultColor = attachmentIndex == 1 ? QVector4D(1.0f, 1.0f, 1.0f, 1.0f) : QVector4D();
			QVector4D clearColor = colorClearColors.value(attachmentIndex, defaultColor);
			for (const QVector<Surface*>& bank : colorBufferBanks)
			{
				Surface* surface = bank[attachmentIndex];
				surface->Resize(attachmentSize);
				if (hasClear && !ClearColorSurface(surface, clearColor))
				{
					return false;
				}
			}
			if (attachmentState.GetReadBank(attachmentIndex) < 0)
			{
				attachmentState.CommitWrites({attachmentIndex});
			}
			int readBank = attachmentState.GetReadBank(attachmentIndex);
			currentColorBuffers[attachmentIndex] = colorBufferBanks[readBank][attachmentIndex];
		}
		if (colorFormats.value(0).isInteger)
		{
			lastRenderError = "Native scene color cannot seed an integer colortex0 without pack geometry programs.";
			return false;
		}
		// Seed the actual pack format, so flip=false retains the pack's input rather than an external texture.
		GLint previousReadFramebuffer = 0;
		GLint previousDrawFramebuffer = 0;
		GFX->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
		GFX->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
		GLboolean hasScissor = GFX->glIsEnabled(GL_SCISSOR_TEST);
		GFX->glDisable(GL_SCISSOR_TEST);
		GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, sourceSurface->frameBuffer->glFboId);
		GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, currentColorBuffers[0]->frameBuffer->glFboId);
		QSize seedSize = currentColorBuffers[0]->size;
		GFX->glBlitFramebuffer(0, 0, sourceSurface->size.width(), sourceSurface->size.height(),
			0, 0, seedSize.width(), seedSize.height(), GL_COLOR_BUFFER_BIT, GL_NEAREST);
		GFX->glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
		GFX->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
		if (hasScissor)
		{
			GFX->glEnable(GL_SCISSOR_TEST);
		}
		replacedCustomAttachments.clear();
		if (!RenderShadows(sourceSurface, colorTarget, currentColorBuffers))
		{
			return false;
		}
		if (!RenderSky(sourceSurface, colorTarget, currentColorBuffers))
		{
			return false;
		}
		if (!RenderGeometry(sourceSurface, colorTarget, currentColorBuffers))
		{
			return false;
		}
		QString previousStage;
		bool hasRenderedWater = false;
		for (IntType stageIndex = 0; stageIndex < postShaders.size(); stageIndex++)
		{
			Shader* stageShader = postShaders[stageIndex];
			QString stage = stageShader->name.startsWith("shaderpack_deferred") ? "deferred" : "composite";
			if (stage == "composite" && !hasRenderedWater)
			{
				replacedCustomAttachments.clear();
				if (!RenderWater(sourceSurface, colorTarget, currentColorBuffers, attachmentState))
				{
					return false;
				}
				hasRenderedWater = true;
			}
			if (stage != previousStage)
			{
				QVector<int> preFlips = ShaderPackRouting::SelectFlips({}, bufferFlips.value("shaderpack_" + stage + "_pre"));
				attachmentState.CommitWrites(preFlips);
				for (int attachmentIndex : preFlips)
				{
					int readBank = attachmentState.GetReadBank(attachmentIndex);
					currentColorBuffers[attachmentIndex] = colorBufferBanks[readBank][attachmentIndex];
				}
				// Each chain binds its stage textures after its pre-flips; later 2D flips replace those bindings.
				replacedCustomAttachments.clear();
				previousStage = stage;
			}
			if (stageShader->usesPackCompute)
			{
				if (!ApplyShader(stageShader, sourceSurface, currentColorBuffers))
				{
					return false;
				}
				for (int attachment : stageShader->packImageAttachments)
				{
					replacedCustomAttachments.insert(attachment);
#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
					if (diagnosticObserver)
					{
						diagnosticObserver(stageShader->name + "/" + QString::number(attachment), currentColorBuffers[attachment]);
					}
#endif
				}
				continue;
			}
			BoolType isFinalPass = stageShader == finalShader;
			QVector<int> outputAttachments = stageShader->packOutputAttachments;
			if (isFinalPass)
			{
				// OptiFine final writes the display framebuffer, outside the colortex bank.
				outputAttachments = { 0 };
			}
			QVector<Surface*> outputColorBuffers;
			QVector<GLenum> drawBuffers;
			QSize passSize;
			for (int attachmentIndex : outputAttachments)
			{
				Surface* outputSurface = displaySurface;
				if (!isFinalPass && attachmentIndex >= 0)
				{
					int writeBank = attachmentState.GetWriteBank(attachmentIndex);
					outputSurface = colorBufferBanks[writeBank][attachmentIndex];
				}
				GLenum drawBuffer = GL_NONE;
				if (attachmentIndex >= 0)
				{
					if (passSize.isValid() && passSize != outputSurface->size)
					{
						lastRenderError = stageShader->name + ": output buffers have different dimensions.";
						return false;
					}
					passSize = outputSurface->size;
					drawBuffer = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(outputColorBuffers.size());
				}
				outputColorBuffers.append(outputSurface);
				drawBuffers.append(drawBuffer);
			}

			GFX->SubmitBatch();
			GFX->ResetMRT();
			GFX->surface->EndUse();
			GFX->surface = outputColorBuffers[0];
			if (!GFX->surface->BeginUse())
			{
				restoreTarget();
				return false;
			}
			for (IntType bufferIndex = 1; bufferIndex < outputColorBuffers.size(); bufferIndex++)
			{
				if (outputAttachments[bufferIndex] >= 0)
				{
					GFX->SetMRTIndex(bufferIndex, outputColorBuffers[bufferIndex]->frameBuffer);
				}
			}
			GFX->glDrawBuffers(drawBuffers.size(), drawBuffers.constData());
			if (passSize.isValid())
			{
				GFX->glViewport(0, 0, passSize.width(), passSize.height());
			}
			if (GFX->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			{
				restoreTarget();
				return false;
			}

			if (!ApplyShader(stageShader, sourceSurface, currentColorBuffers))
			{
				restoreTarget();
				return false;
			}

			if (!restoreTarget())
			{
				return false;
			}

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
			if (diagnosticObserver)
			{
				for (int outputIndex = 0; outputIndex < outputAttachments.size(); outputIndex++)
				{
					if (outputAttachments[outputIndex] >= 0)
					{
						QString outputName = stageShader->name + "/" + QString::number(outputAttachments[outputIndex]);
						diagnosticObserver(outputName, outputColorBuffers[outputIndex]);
					}
				}
			}
#endif

			if (!isFinalPass)
			{
				QVector<int> flippedAttachments = ShaderPackRouting::SelectFlips(outputAttachments, bufferFlips.value(stageShader->name));
				attachmentState.CommitWrites(flippedAttachments);
				for (int attachmentIndex : flippedAttachments)
				{
					if (attachmentIndex >= 0)
					{
						int readBank = attachmentState.GetReadBank(attachmentIndex);
						currentColorBuffers[attachmentIndex] = colorBufferBanks[readBank][attachmentIndex];
						replacedCustomAttachments.insert(attachmentIndex);
					}
				}
			}
		}

		if (!currentColorBuffers.isEmpty())
		{
			IntType previousBlendSrcFactor = GFX->blendSrcFactor;
			IntType previousBlendDstFactor = GFX->blendDstFactor;
			IntType previousBlendAlphaSrcFactor = GFX->blendAlphaSrcFactor;
			IntType previousBlendAlphaDstFactor = GFX->blendAlphaDstFactor;
			GFX->SetBlendingFuncs(bm_one, bm_zero, bm_one, bm_zero);
			GLboolean previousColorMask[4] = {};
			if (preservesNativeAlpha)
			{
				// OptiFine presents final RGB directly. Mine-imator needs the native coverage for post effects and export.
				GFX->glGetBooleanv(GL_COLOR_WRITEMASK, previousColorMask);
				GFX->glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, previousColorMask[3]);
				RealType widthScale = static_cast<RealType>(finalTarget->size.width()) / sourceSurface->size.width();
				RealType heightScale = static_cast<RealType>(finalTarget->size.height()) / sourceSurface->size.height();
				draw_surface_ext(sourceSurface->id, 0, 0, widthScale, heightScale, 0.0, c_white, 1.0);
				GFX->SubmitBatch();
				GFX->glColorMask(previousColorMask[0], previousColorMask[1], previousColorMask[2], GL_FALSE);
			}
			Surface* resultSurface = finalShader ? displaySurface : currentColorBuffers.first();
			draw_surface(resultSurface->id, 0, 0);
			GFX->SubmitBatch();
			if (preservesNativeAlpha)
			{
				GFX->glColorMask(previousColorMask[0], previousColorMask[1], previousColorMask[2], previousColorMask[3]);
			}
			GFX->SetBlendingFuncs(previousBlendSrcFactor, previousBlendDstFactor,
				previousBlendAlphaSrcFactor, previousBlendAlphaDstFactor);
		}
		if (currentScene && currentScene->isValid)
		{
			currentScene->customSmoothHistory = trialHistory;
			currentScene->CommitFrame(activeFrameMilliseconds);
		}
		colorTarget.attachments = attachmentState;
		colorTarget.hasCompletedFrame = true;
		return true;
#else
		Q_UNUSED(sourceSurface);
		Q_UNUSED(preservesNativeAlpha);
		return false;
#endif
	}

	BoolType ShaderPackRenderer::ApplyShader(Shader* stageShader, Surface* sourceSurface,
		const QVector<Surface*>& sourceColorBuffers, const QVector<ShaderPackGeometryDraw>* geometry)
	{
#if API_OPENGL
		if (!stageShader || !stageShader->IsLoaded() || !sourceSurface || !GFX->surface || sourceSurface == GFX->surface)
		{
			return false;
		}
		QString programStage = "composite";
		if (geometry)
		{
			programStage = stageShader == shadowShader ? "shadow" : "gbuffers";
		}
		else if (stageShader->name.startsWith("shaderpack_deferred"))
		{
			programStage = "deferred";
		}
		if (geometry)
		{
			for (const ShaderPackGeometryDraw& draw : *geometry)
			{
				if (!draw.vertices.isCreated() || !draw.indices.isCreated())
				{
					lastRenderError = "A retained shader-pack mesh buffer is unavailable.";
					return false;
				}
			}
		}
		for (const StringType& samplerName : stageShader->samplerNameMap.keys())
		{
			QString name = samplerName.QStr();
			if (geometry && (name == "miPackTexture" || name == "texture" || name == "tex" || name == "gtexture"))
			{
				continue;
			}
			int uniformIndex = static_cast<int>(stageShader->uniformNameMap.value(samplerName, -1));
			QString samplerType = stageShader->uniforms[uniformIndex].typeName;
			const ShaderPackTexture* customTexture = FindCustomTexture(name, samplerType, programStage);
			if (customTexture)
			{
				if (!customTexture->MatchesSampler(samplerType))
				{
					lastRenderError = stageShader->name + ": custom texture numeric class does not match " + samplerType + " " + name;
					return false;
				}
				continue;
			}
			if (samplerType != "sampler2D" && samplerType != "isampler2D" && samplerType != "usampler2D" && samplerType != "sampler2DShadow")
			{
				lastRenderError = stageShader->name + ": no custom texture is available for " + samplerType + " " + name;
				return false;
			}
			int attachmentIndex = ShaderPackRouting::FindAttachment(name);
			if (attachmentIndex < 0 || attachmentIndex >= sourceColorBuffers.size())
			{
				continue;
			}
			Surface* inputSurface = sourceColorBuffers[attachmentIndex];
			if (!inputSurface)
			{
				lastRenderError = stageShader->name + ": no scene color input is available for " + name;
				return false;
			}
			FrameBuffer* input = inputSurface->frameBuffer;
			bool hasIntegerStorage = input->glColorInternalFormat && input->glColorPixelFormat == GL_RGBA_INTEGER;
			bool hasUnsignedStorage = hasIntegerStorage && input->glColorPixelType == GL_UNSIGNED_INT;
			bool needsUnsignedStorage = samplerType == "usampler2D";
			bool needsSignedStorage = samplerType == "isampler2D";
			bool needsIntegerStorage = needsUnsignedStorage || needsSignedStorage;
			if (hasIntegerStorage != needsIntegerStorage || (hasIntegerStorage && hasUnsignedStorage != needsUnsignedStorage))
			{
				lastRenderError = stageShader->name + ": " + name + " uses " + samplerType +
					" with incompatible attachment storage. Required custom textures or geometry inputs are unavailable.";
				return false;
			}
		}

		GFX->SubmitBatch();
		QHash<int, bool> mipmapFlags = stageMipmapFlags.value(stageShader);
		for (auto flag = mipmapFlags.constBegin(); flag != mipmapFlags.constEnd(); ++flag)
		{
			if (!flag.value())
			{
				continue;
			}
			int attachmentIndex = flag.key();
			QString samplerName = "colortex" + QString::number(attachmentIndex);
			const ShaderPackTexture* customTexture = FindCustomTexture(samplerName, "sampler2D", programStage);
			GLuint textureId = 0;
			bool isInteger = false;
			if (customTexture)
			{
				textureId = customTexture->textureId;
				isInteger = customTexture->format.isInteger;
			}
			else
			{
				FrameBuffer* framebuffer = sourceColorBuffers[attachmentIndex]->frameBuffer;
				textureId = static_cast<GLuint>(framebuffer->GetColorTexId());
				isInteger = framebuffer->glColorInternalFormat && framebuffer->glColorPixelFormat == GL_RGBA_INTEGER;
			}
			if (!ShaderPackGL::GenerateColorMipmaps(textureId, isInteger, lastRenderError))
			{
				lastRenderError = stageShader->name + ": " + lastRenderError;
				return false;
			}
			generatedMipmapTextures.insert(textureId);
		}

		BoolType previousDepthTest = GFX->depthTest;
		BoolType previousDepthWrite = GFX->depthMask;
		BoolType previousCulling = GFX->culling;
		BoolType previousCullFront = GFX->cullFront;
		IntType previousBlendSrcFactor = GFX->blendSrcFactor;
		IntType previousBlendDstFactor = GFX->blendDstFactor;
		IntType previousBlendAlphaSrcFactor = GFX->blendAlphaSrcFactor;
		IntType previousBlendAlphaDstFactor = GFX->blendAlphaDstFactor;
		Shader* previousShader = GFX->shader;
		QVector<GLint> previousSamplers(stageShader->numSamplers, 0);
		for (int samplerIndex = 0; samplerIndex < previousSamplers.size(); samplerIndex++)
		{
			GFX->glGetIntegeri_v(GL_SAMPLER_BINDING, static_cast<GLuint>(samplerIndex), &previousSamplers[samplerIndex]);
		}
		GFX->SubmitBatch();
		if (previousShader)
		{
			previousShader->EndUse();
		}

		GFX->shader = stageShader;
		if (!stageShader->BeginUse())
		{
			GFX->shader = previousShader;
			if (previousShader)
			{
				previousShader->BeginUse();
			}
			return false;
		}
		UpdateNativeResourceTextures(geometry, programStage);

		bool hasGeometryDepth = geometry && stageShader != skyShader;
		GFX->SetDepthTest(hasGeometryDepth);
		GFX->SetDepthWrite(hasGeometryDepth);
		GFX->SetCulling(false);
		GFX->SetBlendingFuncs(bm_one, bm_zero, bm_one, bm_zero);
		// Legacy sampler names refer to the same numbered color attachments in OptiFine.
		for (const StringType& samplerName : stageShader->samplerNameMap.keys())
		{
			QString samplerNameText = samplerName.QStr();
			IntType uniformIndex = stageShader->uniformNameMap.value(samplerName, -1);
			QString samplerType = stageShader->uniforms[uniformIndex].typeName;
			if (geometry && (samplerNameText == "normals" || samplerNameText == "specular"))
			{
				IntType textureId = samplerNameText == "normals" ? normalFallbackTexture : clearSurface->frameBuffer->GetColorTexId();
				stageShader->SubmitOpenGLTexture(samplerName, textureId);
				continue;
			}
			const ShaderPackTexture* customTexture = FindCustomTexture(samplerNameText, samplerType, programStage);
			if (customTexture)
			{
				stageShader->SubmitOpenGLTexture(samplerName, customTexture->textureId, customTexture->target, true);
				continue;
			}
			IntType attachmentIndex = ShaderPackRouting::FindAttachment(samplerNameText);
			bool isColorAttachment = attachmentIndex >= 0;
			IntType textureId = clearSurface->frameBuffer->GetColorTexId();
			if (activeShadowTarget && (samplerNameText.startsWith("shadow") || samplerNameText == "watershadow"))
			{
				if (samplerNameText.startsWith("shadowcolor"))
				{
					QString suffix = samplerNameText.mid(QString("shadowcolor").size());
					int shadowColor = suffix.isEmpty() ? 0 : suffix.toInt();
					Surface* colorSurface = activeShadowTarget->shadowColors.value(shadowColor, nullptr);
					textureId = colorSurface ? colorSurface->frameBuffer->GetColorTexId() : textureId;
				}
				else
				{
					textureId = activeShadowTarget->shadowDepthTexture;
					if (samplerType == "sampler2DShadow")
					{
						stageShader->samplerState[stageShader->GetSamplerIndex(samplerName)].glSamplerObject = shadowComparisonSampler;
					}
				}
			}
			else if (isColorAttachment && attachmentIndex < sourceColorBuffers.size())
			{
				textureId = sourceColorBuffers[attachmentIndex]->frameBuffer->GetColorTexId();
			}
			else
			{
				if (samplerType == "sampler2DShadow")
				{
					textureId = shadowFallbackTexture;
				}
				else if (samplerNameText.startsWith("depthtex") || samplerNameText == "gdepthtex")
				{
					bool hasSceneDepth = currentScene && currentScene->isValid;
					textureId = hasSceneDepth ? currentScene->depth.GetTextureId() : depthFallbackTexture;
					if (activeGeometryDepthTexture && !geometry)
					{
						textureId = activeGeometryDepthTexture;
					}
					if (activeGeometryDepthTexture && stageShader == waterShader)
					{
						textureId = activeGeometryDepthTexture;
					}
					if (activeWaterDepthTexture && !geometry && (samplerNameText == "depthtex0" || samplerNameText == "gdepthtex"))
					{
						textureId = activeWaterDepthTexture;
					}
				}
				else if (samplerNameText.startsWith("shadowtex") ||
					samplerNameText == "shadow" || samplerNameText == "watershadow")
				{
					textureId = depthFallbackTexture;
				}
			}
			// Every active sampler gets its own unit, including comparison samplers.
			// Leaving these at unit zero makes mixed sampler types invalidate the draw.
			GLenum mipFilter = 0;
			if (generatedMipmapTextures.contains(static_cast<GLuint>(textureId)))
			{
				bool isIntegerSampler = samplerType == "isampler2D" || samplerType == "usampler2D";
				mipFilter = isIntegerSampler ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
			}
			stageShader->SubmitOpenGLTexture(samplerName, textureId, GL_TEXTURE_2D, false, mipFilter);
			IntType samplerIndex = stageShader->GetSamplerIndex(samplerName);
			bool isIntegerSampler = samplerType == "isampler2D" || samplerType == "usampler2D";
			// Pack render-target filtering is independent of the native block texture/UI filtering switch.
			// Floating color buffers interpolate by default; integer storage and raw scene depth stay nearest.
			bool hasInterpolatedColor = (isColorAttachment || samplerNameText.startsWith("shadowcolor")) && !isIntegerSampler;
			stageShader->samplerState[samplerIndex].filter = hasInterpolatedColor;
		}

		SubmitFrameUniforms(stageShader);
		bool hasExecuted = true;
		if (stageShader->usesPackCompute)
		{
			hasExecuted = DispatchComputeStage(stageShader, sourceColorBuffers);
			if (hasExecuted)
			{
				computeDispatchCount++;
			}
		}
		else if (geometry && currentScene)
		{
			stageShader->SubmitMatrix(Shader::M, Matrix::Identity());
			QMatrix4x4 view = stageShader == shadowShader ? shadowCasterModelView : currentScene->camera.modelView;
			QMatrix4x4 projection = stageShader == shadowShader ? shadowProjection : currentScene->camera.projection;
			stageShader->SubmitMatrix(Shader::V, ToEngineMatrix(view));
			stageShader->SubmitMatrix(Shader::P, ToEngineMatrix(projection));
			// OptiFine uses a negative ID for unmatched blocks; zero is a special path in BSL materials.
			stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackEntity"), -1.0f, 0.0f, 0.0f, 0.0f);
			QMatrix4x4 axis;
			float unitScale = 1.0f / currentScene->nativeUnitsPerBlock;
			if (currentScene->isNativeZUp)
			{
				axis.fill(0.0f);
				axis(0, 0) = unitScale;
				axis(1, 2) = unitScale;
				axis(2, 1) = -unitScale;
				axis(3, 3) = 1.0f;
			}
			else
			{
				axis.scale(unitScale);
			}
			QMatrix4x4 relative;
			QVector3D coordinateOrigin = stageShader == shadowShader ? shadowOrigin : currentScene->camera.position;
			relative.translate(-coordinateOrigin);
			stageShader->SubmitMat4(stageShader->GetUniformIndex("miPackNativeAxes"), ToEngineMatrix(axis));
			const QVector3D& cameraPosition = coordinateOrigin;
			stageShader->SubmitVec3(stageShader->GetUniformIndex("miPackCameraPosition"), cameraPosition.x(), cameraPosition.y(), cameraPosition.z());
			GLint previousVertices = 0;
			GLint previousIndices = 0;
			GFX->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousVertices);
			GFX->glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &previousIndices);
			IntType atlasSizeIndex = stageShader->GetUniformIndex("atlasSize");
			QHash<GLuint, QSize> atlasDimensions;
			for (const ShaderPackGeometryDraw& draw : *geometry)
			{
				if (stageShader != shadowShader && stageShader != skyShader && waterShader && draw.isWater != (stageShader == waterShader))
				{
					continue;
				}
				QMatrix4x4 model = relative * axis * draw.model;
				QMatrix4x4 normal = model.inverted().transposed();
				stageShader->SubmitMat4(stageShader->GetUniformIndex("miPackModelMatrix"), ToEngineMatrix(model));
				stageShader->SubmitMat4(stageShader->GetUniformIndex("miPackNormalMatrix"), ToEngineMatrix(normal));
				stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackTint"), draw.tint.x(), draw.tint.y(), draw.tint.z(), draw.tint.w());
				stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackUvRect"), draw.uvRect.x(), draw.uvRect.y(), draw.uvRect.z(), draw.uvRect.w());
				stageShader->SubmitInt(stageShader->GetUniformIndex("miPackRepeat"), draw.hasRepeatingAlbedo ? 1 : 0);
				const ShaderPackMaterialTexture materialMaps[] = {draw.normalMap, draw.specularMap};
				const QStringList materialSamplers = {"normals", "specular"};
				const QStringList materialRects = {"miPackNormalUvRect", "miPackSpecularUvRect"};
				for (int materialIndex = 0; materialIndex < 2; materialIndex++)
				{
					const ShaderPackMaterialTexture& material = materialMaps[materialIndex];
					IntType fallback = materialIndex == 0 ? normalFallbackTexture : clearSurface->frameBuffer->GetColorTexId();
					IntType textureId = material.texture > 0 ? material.texture : fallback;
					const QVector4D& rect = material.uvRect;
					stageShader->SubmitVec4(stageShader->GetUniformIndex(materialRects[materialIndex]), rect.x(), rect.y(), rect.z(), rect.w());
					IntType samplerIndex = stageShader->GetSamplerIndex(materialSamplers[materialIndex]);
					if (samplerIndex >= 0)
					{
						stageShader->SubmitOpenGLTexture(materialSamplers[materialIndex], textureId);
						stageShader->samplerState[samplerIndex].filter = material.hasFiltering;
					}
				}
				stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackWindMotion"), draw.windMotion.x(), draw.windMotion.y(), draw.windMotion.z(), draw.windMotion.w());
				stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackWindDirection"), draw.windDirection.x(), draw.windDirection.y(), draw.windDirection.z(), draw.windDirection.w());
				stageShader->SubmitFloat(stageShader->GetUniformIndex("miPackWindEnable"), draw.windEnable);
				float materialId = draw.isWater ? static_cast<float>(waterBlockId) : -1.0f;
				stageShader->SubmitVec4(stageShader->GetUniformIndex("miPackEntity"), materialId, 0.0f, 0.0f, 0.0f);
				IntType albedo = draw.albedoTexture ? draw.albedoTexture : albedoFallbackTexture;
				if (atlasSizeIndex >= 0)
				{
					GLuint textureId = static_cast<GLuint>(albedo);
					if (!atlasDimensions.contains(textureId))
					{
						GLint previousTexture = 0;
						GLint textureWidth = 0;
						GLint textureHeight = 0;
						GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
						GFX->glBindTexture(GL_TEXTURE_2D, textureId);
						GFX->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &textureWidth);
						GFX->glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &textureHeight);
						GFX->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
						// Pack UVs address the physical texture page, including its atlas regions.
						atlasDimensions.insert(textureId, QSize(textureWidth, textureHeight));
					}
					QSize dimensions = atlasDimensions.value(textureId);
					const Shader::UniformState& uniform = stageShader->uniforms[atlasSizeIndex];
					if (uniform.typeName == "ivec2")
					{
						GFX->glUniform2i(uniform.glLocation, dimensions.width(), dimensions.height());
					}
					else
					{
						stageShader->SubmitVec2(atlasSizeIndex, static_cast<float>(dimensions.width()),
							static_cast<float>(dimensions.height()));
					}
				}
				for (const QString& samplerName : {QString("miPackTexture"), QString("texture"), QString("tex"), QString("gtexture")})
				{
					if (stageShader->GetSamplerIndex(samplerName) >= 0)
					{
						stageShader->SubmitOpenGLTexture(samplerName, albedo);
						IntType samplerIndex = stageShader->GetSamplerIndex(samplerName);
						stageShader->samplerState[samplerIndex].filter = draw.hasFilteredAlbedo;
						stageShader->samplerState[samplerIndex].mipMap = draw.hasAlbedoMipmaps;
					}
				}
				// Shadow casters must include both sides of thin block faces. Reusing the
				// camera material's culling drops rear faces and creates bright leaks at block seams.
				if (stageShader == shadowShader)
				{
					GFX->SetCulling(false);
				}
				else
				{
					GFX->SetCulling(draw.hasCulling);
				}
				if (stageShader == waterShader)
				{
					GFX->SetBlendingFuncs(bm_src_alpha, bm_inv_src_alpha, bm_one, bm_zero);
				}
				GFX->SetCullFrontFace(draw.cullsFront);
				GFX->glBindBuffer(GL_ARRAY_BUFFER, draw.vertices.bufferId());
				GFX->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, draw.indices.bufferId());
				stageShader->SubmitVertices(Shader::TRIANGLE_LIST, draw.indexCount);
				if (stageShader != shadowShader && stageShader != skyShader)
				{
					renderedGeometryDrawCount++;
				}
			}
			GFX->glBindBuffer(GL_ARRAY_BUFFER, previousVertices);
			GFX->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, previousIndices);
		}
		else
		{
			// OptiFine's normalized quad also needs its matching legacy fixed-function projection.
			stageShader->SubmitMatrix(Shader::M, Matrix::Identity());
			stageShader->SubmitMatrix(Shader::V, Matrix::Identity());
			stageShader->SubmitMatrix(Shader::P, Matrix::Ortho(0.0, 1.0, 0.0, 1.0, 0.0, 1.0));
			PR->Begin(pr_trianglestrip);
			PR->depth = 0.0;
			PR->Add(PrimitiveVertex(QPointF(0, 0), QPointF(0, 0)));
			PR->Add(PrimitiveVertex(QPointF(1, 0), QPointF(1, 0)));
			PR->Add(PrimitiveVertex(QPointF(0, 1), QPointF(0, 1)));
			PR->Add(PrimitiveVertex(QPointF(1, 1), QPointF(1, 1)));
			PR->SubmitBatch(false);
		}

		stageShader->EndUse();
		for (int samplerIndex = 0; samplerIndex < stageShader->numSamplers; samplerIndex++)
		{
			QOpenGLContext::currentContext()->extraFunctions()->glBindSampler(static_cast<GLuint>(samplerIndex), previousSamplers[samplerIndex]);
		}
		GFX->shader = previousShader;
		if (previousShader)
		{
			previousShader->BeginUse();
		}
		GFX->SetBlendingFuncs(previousBlendSrcFactor, previousBlendDstFactor,
			previousBlendAlphaSrcFactor, previousBlendAlphaDstFactor);
		GFX->SetDepthTest(previousDepthTest);
		GFX->SetDepthWrite(previousDepthWrite);
		GFX->SetCullFrontFace(previousCullFront);
		GFX->SetCulling(previousCulling);
		return hasExecuted;
#else
		Q_UNUSED(stageShader);
		Q_UNUSED(sourceSurface);
		Q_UNUSED(sourceColorBuffers);
		Q_UNUSED(geometry);
		return false;
#endif
	}

	BoolType shaderpack_set_archive(StringType path)
	{
		if (path.IsEmpty())
		{
			ShaderPackRenderer::Instance().Close();
			return true;
		}

		QString error;
		if (!ShaderPackRenderer::Instance().Open(path, error))
		{
			WARNING("Shader pack: " + error);
			return false;
		}
		return true;
	}

	BoolType shaderpack_is_loaded()
	{
		return ShaderPackRenderer::Instance().IsReady();
	}

	// Returns whether the active pack permits native block clouds in preview and export passes.
	BoolType shaderpack_has_native_clouds()
	{
		return ShaderPackRenderer::Instance().HasNativeClouds();
	}

	// Selects the target's scene inputs; completed samples may reuse their last capture.
	BoolType shaderpack_begin_scene(IntType targetId, BoolType keepPrevious)
	{
		return ShaderPackRenderer::Instance().BeginScene(targetId, keepPrevious);
	}

	// Tags later native mesh captures, flushing submissions at the opaque/water boundary.
	BoolType shaderpack_set_water(BoolType isWater)
	{
		ShaderPackRenderer::Instance().SetWaterMaterial(isWater);
		return isWater;
	}

	// Checks the supplied scenery buffer and camera against the current model transform.
	void shaderpack_check_scenery_water(IntType bufferId, VecType cameraPosition)
	{
		ShaderPackRenderer::Instance().CheckSceneryWater(bufferId, cameraPosition);
	}

	// Preserves the selected native material map for pack replay even when the native shader does not sample it.
	BoolType shaderpack_set_material_texture(IntType assetId, StringType channel, BoolType isSurface, BoolType hasFiltering)
	{
		ShaderPackRenderer::Instance().SetMaterialTexture(assetId, channel.QStr(), isSurface, hasFiltering);
		return true;
	}

	// Starts retaining native model mesh submissions for the current shader-pack scene target.
	BoolType shaderpack_begin_geometry()
	{
		return ShaderPackRenderer::Instance().BeginGeometryCapture();
	}

	// Captures validated target-specific environment inputs from GML, converting colors and native axes/units.
	BoolType shaderpack_set_environment(RealType skyDegrees, RealType seconds, VecType sunDirection,
		IntType skyColor, IntType fogColor, RealType fogStart, RealType fogEnd, BoolType isEyeUnderwater,
		RealType rainStrength, RealType thunderStrength)
	{
		ShaderPackEnvironment environment;
		QColor nativeSky = GFX->IntToQColor(skyColor);
		QColor nativeFog = GFX->IntToQColor(fogColor);
		QVector3D normalizedSky(nativeSky.redF(), nativeSky.greenF(), nativeSky.blueF());
		QVector3D normalizedFog(nativeFog.redF(), nativeFog.greenF(), nativeFog.blueF());
		QVector3D nativeSun(sunDirection.x, sunDirection.y, sunDirection.z);
		if (!environment.SetFromNative(skyDegrees, seconds, nativeSun, normalizedSky, normalizedFog, fogStart, fogEnd, 16.0f))
		{
			return false;
		}
		environment.isEyeUnderwater = isEyeUnderwater;
		if (!std::isfinite(rainStrength) || !std::isfinite(thunderStrength))
		{
			return false;
		}
		environment.rainStrength = static_cast<float>(std::clamp(rainStrength, 0.0, 1.0));
		environment.thunderStrength = static_cast<float>(std::clamp(thunderStrength, 0.0, 1.0));
		ShaderPackRenderer::Instance().SetEnvironment(environment);
		return true;
	}

	// Captures the current native camera/depth using GML clip, position, and jitter inputs.
	BoolType shaderpack_capture_scene(RealType nearDistance, RealType farDistance,
		VecType cameraPosition, MatrixType jitter)
	{
		return ShaderPackRenderer::Instance().CaptureScene(nearDistance, farDistance, cameraPosition, jitter.matrix);
	}

	// Applies pack RGB to the active application target while retaining the source surface's coverage.
	BoolType shaderpack_apply(IntType sourceSurfaceId)
	{
		return ShaderPackRenderer::Instance().ApplyToCurrentSurface(FindSurface(sourceSurfaceId), true);
	}
}
