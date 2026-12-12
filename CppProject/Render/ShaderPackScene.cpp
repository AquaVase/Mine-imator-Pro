#include "ShaderPackScene.hpp"

#include <QOpenGLContext>
#include <QOpenGLFunctions_3_1>
#include <QVector>

#include <cmath>
#include <algorithm>
#include <limits>

namespace
{
	// Preserves caller state while the standalone depth converter binds its own GL objects.
	struct DepthCaptureState
	{
		// Reads the framebuffer, shader, vertex, texture, viewport, and raster state from GL.
		explicit DepthCaptureState(QOpenGLFunctions_3_1& functions) : functions(functions)
		{
			functions.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
			functions.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFramebuffer);
			functions.glGetIntegerv(GL_CURRENT_PROGRAM, &program);
			functions.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertexArray);
			functions.glGetIntegerv(GL_VIEWPORT, viewport);
			functions.glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
			functions.glActiveTexture(GL_TEXTURE0);
			functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureZero);
			functions.glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
			functions.glGetBooleanv(GL_COLOR_WRITEMASK, colorWrite);
			for (GLenum capability : capabilities)
			{
				enabledStates.append(functions.glIsEnabled(capability));
			}
		}

		// Restores all state read by the constructor, including separate read/draw framebuffers.
		~DepthCaptureState()
		{
			functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
			functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFramebuffer);
			functions.glUseProgram(program);
			functions.glBindVertexArray(vertexArray);
			functions.glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
			functions.glActiveTexture(GL_TEXTURE0);
			functions.glBindTexture(GL_TEXTURE_2D, textureZero);
			functions.glActiveTexture(activeTexture);
			functions.glDepthMask(depthWrite);
			functions.glColorMask(colorWrite[0], colorWrite[1], colorWrite[2], colorWrite[3]);
			for (int stateIndex = 0; stateIndex < capabilities.size(); stateIndex++)
			{
				if (enabledStates[stateIndex])
				{
					functions.glEnable(capabilities[stateIndex]);
				}
				else
				{
					functions.glDisable(capabilities[stateIndex]);
				}
			}
		}

		QOpenGLFunctions_3_1& functions;
		GLint readFramebuffer = 0;
		GLint drawFramebuffer = 0;
		GLint program = 0;
		GLint vertexArray = 0;
		GLint viewport[4] = {};
		GLint activeTexture = GL_TEXTURE0;
		GLint textureZero = 0;
		GLboolean depthWrite = GL_TRUE;
		GLboolean colorWrite[4] = {};
		const QVector<GLenum> capabilities = {
			GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST,
			GL_STENCIL_TEST, GL_FRAMEBUFFER_SRGB, GL_RASTERIZER_DISCARD
		};
		QVector<GLboolean> enabledStates;
	};
}

namespace CppProject
{
	bool ShaderPackEnvironment::SetFromNative(double skyDegrees, double seconds, const QVector3D& nativeSun,
		const QVector3D& sky, const QVector3D& fog, float nativeFogStart, float nativeFogEnd, float unitsPerBlock)
	{
		if (!std::isfinite(skyDegrees) || !std::isfinite(seconds) || !std::isfinite(nativeFogStart) ||
			!std::isfinite(nativeFogEnd) || !std::isfinite(unitsPerBlock) || unitsPerBlock <= 0.0f || nativeFogEnd <= nativeFogStart ||
			std::abs(seconds) > std::numeric_limits<float>::max())
		{
			return false;
		}
		for (int componentIndex = 0; componentIndex < 3; componentIndex++)
		{
			if (!std::isfinite(nativeSun[componentIndex]) || !std::isfinite(sky[componentIndex]) || !std::isfinite(fog[componentIndex]))
			{
				return false;
			}
		}
		float sunLengthSquared = nativeSun.lengthSquared();
		float blockFogStart = nativeFogStart / unitsPerBlock;
		float blockFogEnd = nativeFogEnd / unitsPerBlock;
		if (!std::isfinite(sunLengthSquared) || sunLengthSquared < 0.00000001f ||
			!std::isfinite(blockFogStart) || !std::isfinite(blockFogEnd))
		{
			return false;
		}
		// Native sky angle zero places the sun overhead; Minecraft sunAngle 0.25 denotes noon.
		double phase = std::fmod(skyDegrees / 360.0 + 0.25, 1.0);
		if (phase < 0.0)
		{
			phase += 1.0;
		}
		sunAngle = static_cast<float>(phase);
		animationSeconds = seconds;
		sunDirection = QVector3D(nativeSun.x(), nativeSun.z(), -nativeSun.y()).normalized();
		skyColor = sky;
		fogColor = fog;
		fogStart = blockFogStart;
		fogEnd = blockFogEnd;
		return true;
	}

	QVector3D ShaderPackEnvironment::GetSunPosition(const ShaderPackCamera& camera) const
	{
		return camera.modelView.mapVector(sunDirection) * 100.0f;
	}

	QVector3D ShaderPackEnvironment::GetUpPosition(const ShaderPackCamera& camera) const
	{
		return camera.modelView.mapVector(QVector3D(0.0f, 1.0f, 0.0f)) * 100.0f;
	}

	float ShaderPackEnvironment::GetWorldTime() const
	{
		const double pi = 3.14159265358979323846;
		double celestialPhase = std::fmod(static_cast<double>(sunAngle) + 0.75, 1.0);
		double lower = 0.0;
		double upper = 1.0;
		// Vanilla eases its celestial angle; invert the monotonic curve so packs reconstruct the same direction.
		for (int iteration = 0; iteration < 40; iteration++)
		{
			double candidate = (lower + upper) * 0.5;
			double eased = (2.0 * candidate + 0.5 - 0.5 * std::cos(candidate * pi)) / 3.0;
			if (eased < celestialPhase)
			{
				lower = candidate;
			}
			else
			{
				upper = candidate;
			}
		}
		double worldPhase = std::fmod((lower + upper) * 0.5 + 0.25, 1.0);
		return static_cast<float>(worldPhase * 24000.0);
	}

	QVector3D ShaderPackEnvironment::GetCelestialDirection(float pathRotationDegrees) const
	{
		const double pi = 3.14159265358979323846;
		double celestialAngle = (static_cast<double>(sunAngle) - 0.25) * 2.0 * pi;
		double rotation = static_cast<double>(pathRotationDegrees) * pi / 180.0;
		double height = std::cos(celestialAngle);
		return QVector3D(static_cast<float>(-std::sin(celestialAngle)), static_cast<float>(height * std::cos(rotation)),
			static_cast<float>(-height * std::sin(rotation)));
	}

	bool ShaderPackCamera::SetFromNative(const QMatrix4x4& nativeView, const QMatrix4x4& nativeProjection,
		const QVector3D& nativePosition, float nativeNear, float nativeFar,
		float nativeUnitsPerBlock, bool isZUp, QString& error)
	{
		bool hasValidDistances = std::isfinite(nativeNear) && std::isfinite(nativeFar) &&
			std::isfinite(nativeUnitsPerBlock) && nativeNear > 0.0f && nativeFar > nativeNear &&
			nativeUnitsPerBlock > 0.0f;
		if (!hasValidDistances)
		{
			error = "Invalid shader-pack camera clip distances or unit scale.";
			return false;
		}
		for (int elementIndex = 0; elementIndex < 16; elementIndex++)
		{
			if (!std::isfinite(nativeView.constData()[elementIndex]) ||
				!std::isfinite(nativeProjection.constData()[elementIndex]))
			{
				error = "Shader-pack camera matrices contain a nonfinite value.";
				return false;
			}
		}

		QMatrix4x4 nativeFromBlockAxes;
		if (isZUp)
		{
			// Editor (X,Y,Z-up) becomes Minecraft (X,Y-up,Z) with a proper axis rotation.
			nativeFromBlockAxes.setColumn(1, QVector4D(0.0f, 0.0f, 1.0f, 0.0f));
			nativeFromBlockAxes.setColumn(2, QVector4D(0.0f, -1.0f, 0.0f, 0.0f));
			position = QVector3D(nativePosition.x(), nativePosition.z(), -nativePosition.y()) / nativeUnitsPerBlock;
		}
		else
		{
			position = nativePosition / nativeUnitsPerBlock;
		}
		QMatrix4x4 nativeViewRotation = nativeView;
		nativeViewRotation.setColumn(3, QVector4D(0.0f, 0.0f, 0.0f, 1.0f));
		QMatrix4x4 viewHandedness;
		viewHandedness.scale(1.0f, 1.0f, -1.0f);
		QMatrix4x4 rotatedView = nativeViewRotation * nativeFromBlockAxes;
		modelView = viewHandedness * rotatedView;

		QMatrix4x4 nativeFromPackView;
		nativeFromPackView.scale(nativeUnitsPerBlock, nativeUnitsPerBlock, -nativeUnitsPerBlock);
		QMatrix4x4 clipDepthRemap;
		clipDepthRemap(2, 2) = 2.0f;
		clipDepthRemap(2, 3) = -1.0f;
		QMatrix4x4 scaledProjection = nativeProjection * nativeFromPackView;
		projection = clipDepthRemap * scaledProjection;
		// Normalize homogeneous scale so projection[3][2] is -1, as Minecraft packs expect.
		projection *= 1.0f / nativeUnitsPerBlock;
		nearDistance = nativeNear / nativeUnitsPerBlock;
		farDistance = nativeFar / nativeUnitsPerBlock;

		bool isViewInvertible = false;
		bool isProjectionInvertible = false;
		modelView.inverted(&isViewInvertible);
		projection.inverted(&isProjectionInvertible);
		if (!isViewInvertible || !isProjectionInvertible)
		{
			error = "Shader-pack camera matrices are singular.";
			return false;
		}
		return true;
	}

	ShaderPackSceneDepth::ShaderPackSceneDepth()
	{
	}

	ShaderPackSceneDepth::~ShaderPackSceneDepth()
	{
		Close();
	}

	bool ShaderPackSceneDepth::Capture(unsigned int sourceFramebuffer, QSize size, QString& error)
	{
		hasCapturedDepth = false;
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context || sourceFramebuffer == 0 || size.width() <= 0 || size.height() <= 0)
		{
			error = "Shader-pack scene depth requires a current context and a valid source framebuffer.";
			return false;
		}
		if (resourceContext && resourceContext != context)
		{
			error = "Shader-pack scene depth belongs to a different OpenGL context.";
			return false;
		}
		if (!resourceContext && rawTextureId != 0)
		{
			// A destroyed context owns the old numeric handles; prepare fresh resources here.
			Close();
		}
		QOpenGLFunctions_3_1 functions;
		if (!functions.initializeOpenGLFunctions())
		{
			error = "Could not initialize OpenGL depth-copy functions.";
			return false;
		}
		DepthCaptureState savedState(functions);
		resourceContext = context;
		if (!conversionProgram)
		{
			conversionProgram = std::make_unique<QOpenGLShaderProgram>();
			QString vertexSource = "#version 150\n"
				"// Produces a fullscreen triangle from the vertex index; outputs clip position.\n"
				"void main()\n{\n"
				"    vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
				"    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);\n}\n";
			QString fragmentSource = "#version 150\n"
				"uniform sampler2D nativeDepth;\n"
				"out float packDepth;\n"
				"// Converts the native 0..w clip range to Minecraft's -w..w clip range.\n"
				"void main()\n{\n"
				"    float storedDepth = texelFetch(nativeDepth, ivec2(gl_FragCoord.xy), 0).r;\n"
				"    packDepth = clamp(storedDepth * 2.0 - 1.0, 0.0, 1.0);\n}\n";
			if (!conversionProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexSource) ||
				!conversionProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentSource) ||
				!conversionProgram->link())
			{
				error = "Could not compile the shader-pack depth converter: " + conversionProgram->log();
				conversionProgram.reset();
				return false;
			}
		}
		if (!rawTextureId)
		{
			functions.glGenTextures(1, &rawTextureId);
			functions.glGenFramebuffers(1, &rawFramebufferId);
			functions.glGenVertexArrays(1, &vertexArrayId);
		}
		if (textureSize != size || !convertedDepth)
		{
			functions.glBindTexture(GL_TEXTURE_2D, rawTextureId);
			functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, size.width(), size.height(),
				0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
			functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
			functions.glBindFramebuffer(GL_FRAMEBUFFER, rawFramebufferId);
			functions.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, rawTextureId, 0);
			GLenum disabledOutput = GL_NONE;
			functions.glDrawBuffers(1, &disabledOutput);
			functions.glReadBuffer(GL_NONE);
			if (functions.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			{
				error = "Could not prepare the shader-pack depth-copy framebuffer.";
				return false;
			}
			QOpenGLFramebufferObjectFormat depthFormat;
			depthFormat.setInternalTextureFormat(GL_R32F);
			convertedDepth = std::make_unique<QOpenGLFramebufferObject>(size, depthFormat);
			if (!convertedDepth->isValid())
			{
				error = "Could not prepare the shader-pack floating point depth texture.";
				return false;
			}
			textureSize = size;
		}

		// Scissor applies to framebuffer blits as well as draws, so disable it before copying.
		for (GLenum capability : savedState.capabilities)
		{
			functions.glDisable(capability);
		}
		functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, sourceFramebuffer);
		functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rawFramebufferId);
		functions.glBlitFramebuffer(0, 0, size.width(), size.height(), 0, 0, size.width(), size.height(),
			GL_DEPTH_BUFFER_BIT, GL_NEAREST);
		convertedDepth->bind();
		if (!conversionProgram->bind())
		{
			error = "Could not bind the shader-pack depth converter.";
			return false;
		}
		functions.glDepthMask(GL_FALSE);
		functions.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		functions.glViewport(0, 0, size.width(), size.height());
		functions.glActiveTexture(GL_TEXTURE0);
		functions.glBindTexture(GL_TEXTURE_2D, rawTextureId);
		conversionProgram->setUniformValue("nativeDepth", 0);
		functions.glBindVertexArray(vertexArrayId);
		functions.glDrawArrays(GL_TRIANGLES, 0, 3);
		hasCapturedDepth = true;
		return true;
	}

	unsigned int ShaderPackSceneDepth::GetTextureId() const
	{
		if (!hasCapturedDepth || !convertedDepth)
		{
			return 0;
		}
		return convertedDepth->texture();
	}

	void ShaderPackSceneDepth::Close()
	{
		if (resourceContext && resourceContext == QOpenGLContext::currentContext())
		{
			QOpenGLFunctions_3_1 functions;
			if (functions.initializeOpenGLFunctions())
			{
				functions.glDeleteTextures(1, &rawTextureId);
				functions.glDeleteFramebuffers(1, &rawFramebufferId);
				functions.glDeleteVertexArrays(1, &vertexArrayId);
			}
		}
		conversionProgram.reset();
		convertedDepth.reset();
		rawTextureId = 0;
		rawFramebufferId = 0;
		vertexArrayId = 0;
		textureSize = QSize();
		resourceContext.clear();
		hasCapturedDepth = false;
	}

	const ShaderPackCamera& ShaderPackSceneInput::GetPreviousCamera() const
	{
		return hasPreviousFrame ? previousCamera : camera;
	}

	float ShaderPackSceneInput::GetFrameTime(qint64 currentMilliseconds) const
	{
		if (!hasPreviousFrame)
		{
			return 1.0f / 60.0f;
		}
		qint64 elapsedMilliseconds = currentMilliseconds - previousFrameMilliseconds;
		float elapsedSeconds = static_cast<float>(elapsedMilliseconds) / 1000.0f;
		return std::clamp(elapsedSeconds, 0.0001f, 1.0f);
	}

	void ShaderPackSceneInput::CommitFrame(qint64 currentMilliseconds)
	{
		previousCamera = camera;
		previousFrameMilliseconds = currentMilliseconds;
		hasPreviousFrame = true;
		frameIndex++;
	}

	void ShaderPackSceneInput::ResetFrameHistory()
	{
		previousCamera = camera;
		hasPreviousFrame = false;
		previousFrameMilliseconds = 0;
		frameIndex = 0;
		customSmoothHistory.clear();
	}

	ShaderPackSceneInput& ShaderPackSceneCache::Select(qint64 targetId, bool keepPrevious)
	{
		auto& target = targets[targetId];
		if (!target)
		{
			target = std::make_unique<ShaderPackSceneInput>();
		}
		if (!keepPrevious)
		{
			target->isValid = false;
			target->isEyeInsideSceneryWater = false;
		}
		return *target;
	}

	void ShaderPackSceneCache::Release(qint64 targetId)
	{
		targets.erase(targetId);
	}

	void ShaderPackSceneCache::Clear()
	{
		targets.clear();
	}
}
