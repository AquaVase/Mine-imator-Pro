#pragma once

#include <QMatrix4x4>
#include <QOpenGLFramebufferObject>
#include <QOpenGLShaderProgram>
#include <QPointer>
#include <QSize>
#include <QString>
#include <QVector3D>
#include <QHash>
#include "ShaderPackGeometry.hpp"

#include <memory>
#include <map>

namespace CppProject
{
	// Camera-relative Minecraft coordinates corresponding to a native Mine-imator camera.
	struct ShaderPackCamera
	{
		// Converts native camera matrices, world position, and clip distances to block units.
		// Native perspective uses left-handed view Z and clip depth 0..w; output uses -w..w.
		bool SetFromNative(const QMatrix4x4& nativeView, const QMatrix4x4& nativeProjection,
			const QVector3D& nativePosition, float nativeNear, float nativeFar,
			float nativeUnitsPerBlock, bool isZUp, QString& error);

		QMatrix4x4 modelView;
		QMatrix4x4 projection;
		QVector3D position;
		float nearDistance = 0.0f;
		float farDistance = 0.0f;
	};

	// Environment of one captured target; direction uses Minecraft Y-up axes and colors use normalized RGB.
	struct ShaderPackEnvironment
	{
		// Captures native sky phase, timeline seconds, Z-up sun direction, colors, and fog distances in native units.
		// Returns false for invalid inputs, leaving the preceding environment intact.
		bool SetFromNative(double skyDegrees, double seconds, const QVector3D& nativeSun,
			const QVector3D& sky, const QVector3D& fog, float nativeFogStart, float nativeFogEnd, float unitsPerBlock);
		// Returns the sun position in camera/view coordinates, using OptiFine's 100-unit celestial radius.
		QVector3D GetSunPosition(const ShaderPackCamera& camera) const;
		// Returns world-up in camera/view coordinates at the same celestial radius.
		QVector3D GetUpPosition(const ShaderPackCamera& camera) const;
		// Converts geometric sky phase to vanilla's nonlinear time-of-day parameter for pack worldTime inputs.
		float GetWorldTime() const;
		// Returns the standard Minecraft celestial direction for the pack's declared sun-path rotation.
		QVector3D GetCelestialDirection(float pathRotationDegrees) const;

		float sunAngle = 0.25f;
		double animationSeconds = 0.0;
		QVector3D sunDirection = QVector3D(0.35f, 0.8f, 0.45f).normalized();
		QVector3D skyColor = QVector3D(0.48f, 0.68f, 1.0f);
		QVector3D fogColor = QVector3D(0.48f, 0.68f, 1.0f);
		float fogStart = 0.0f;
		float fogEnd = 256.0f;
		float rainStrength = 0.0f;
		float thunderStrength = 0.0f;
		bool isEyeUnderwater = false;
	};

	// Copies native depth/stencil into a texture, then converts native window depth to pack depth.
	struct ShaderPackSceneDepth
	{
		// Starts without GL resources; destruction releases resources in the owning context.
		ShaderPackSceneDepth();
		~ShaderPackSceneDepth();

		ShaderPackSceneDepth(const ShaderPackSceneDepth&) = delete;
		ShaderPackSceneDepth& operator=(const ShaderPackSceneDepth&) = delete;

		// Copies a native DEPTH24_STENCIL8 framebuffer and converts depth .5..1 to 0..1.
		// Restores caller GL state; returns false with an error if resources cannot be prepared.
		bool Capture(unsigned int sourceFramebuffer, QSize size, QString& error);

		// Returns the converted floating point depth texture, or zero before a successful capture.
		unsigned int GetTextureId() const;

		// Releases GL resources; callers must use the owning context when it is still alive.
		void Close();

	private:
		unsigned int rawTextureId = 0;
		unsigned int rawFramebufferId = 0;
		unsigned int vertexArrayId = 0;
		QSize textureSize;
		QPointer<QOpenGLContext> resourceContext;
		std::unique_ptr<QOpenGLShaderProgram> conversionProgram;
		std::unique_ptr<QOpenGLFramebufferObject> convertedDepth;
		bool hasCapturedDepth = false;
	};

	// Scene inputs retained for one preview/export target, including completed high-quality samples.
	struct ShaderPackSceneInput
	{
		// Returns the last rendered camera, or the current camera for the first frame.
		const ShaderPackCamera& GetPreviousCamera() const;
		// Returns elapsed frame seconds with a 1/60 initial step before a completed frame exists.
		float GetFrameTime(qint64 currentMilliseconds) const;
		// Commits current camera/time only after successful rendering and advances the frame index.
		void CommitFrame(qint64 currentMilliseconds);
		// Resets temporal camera/time/smoother state after target resize or an incomplete color frame.
		void ResetFrameHistory();

		ShaderPackCamera camera;
		ShaderPackCamera previousCamera;
		ShaderPackEnvironment environment;
		ShaderPackSceneDepth depth;
		QMatrix4x4 nativeView;
		QMatrix4x4 nativeProjection;
		QSize captureSize;
		bool isValid = false;
		bool hasPreviousFrame = false;
		qint64 previousFrameMilliseconds = 0;
		qint64 frameIndex = 0;
		QHash<QString, double> customSmoothHistory;
		QVector<ShaderPackGeometryDraw> geometry;
		float nativeUnitsPerBlock = 16.0f;
		bool isNativeZUp = true;
		bool isEyeInsideSceneryWater = false;
	};

	// Keeps independently captured cameras/depth for render targets with interleaved updates.
	struct ShaderPackSceneCache
	{
		// Selects a target; optionally preserves its last capture when geometry is not redrawn.
		ShaderPackSceneInput& Select(qint64 targetId, bool keepPrevious);
		// Releases a target's inputs when its surface is freed; has no effect for absent targets.
		void Release(qint64 targetId);
		// Releases every retained target and its GPU resources.
		void Clear();

	private:
		std::map<qint64, std::unique_ptr<ShaderPackSceneInput>> targets;
	};
}
