#pragma once

#include "Common.hpp"
#include "Matrix.hpp"
#include "ShaderPackScene.hpp"
#include "ShaderPackUniforms.hpp"
#include "ShaderPackRouting.hpp"
#include "ShaderPackProperties.hpp"
#include <map>
#include <memory>
#include <QVector4D>
#if API_OPENGL
#include "ShaderPackGL.hpp"
#include "ShaderPackTexture.hpp"
#include <QSharedPointer>
#endif

namespace CppProject
{
	struct Shader;
	struct Bounds;
	struct Surface;
	struct ShaderPackSource;
	struct ShaderPackProperties;

	// Captures native models and executes experimental G-buffer, deferred, composite, and final programs.
	struct ShaderPackRenderer
	{
		// Returns the process-wide shader-pack renderer.
		static ShaderPackRenderer& Instance();

		// Opens a ZIP and compiles selected overworld geometry and post programs; reports errors by reference.
		BoolType Open(const QString& archivePath, QString& error);

		// Releases the selected archive's compiled programs and intermediate surfaces.
		void Close();

		// Returns whether the selected post-processing programs compiled successfully.
		BoolType IsReady() const;
		// Returns whether the selected pack permits native block clouds; true when no pack is loaded.
		BoolType HasNativeClouds() const;

		// Selects a render target's inputs; completed high-quality samples may retain their capture.
		BoolType BeginScene(IntType targetId, BoolType keepPrevious);

		// Begins recording model draws for the selected target; returns false without an active shader pack.
		BoolType BeginGeometryCapture();
		// Updates the current target's scene-derived environment; ignored when no target is selected.
		void SetEnvironment(const ShaderPackEnvironment& environment);
		// Flushes prior native draws before changing the material tag for subsequently captured meshes.
		void SetWaterMaterial(BoolType isWater);
		// Checks the camera against fluid cells in the currently transformed scenery buffer.
		void CheckSceneryWater(IntType bufferId, const VecType& cameraPosition);
		// Retains the normal/specular image selected by the native material, including optimized-out native samplers.
		void SetMaterialTexture(IntType assetId, const QString& type, bool isSurface, bool hasFiltering);
		// Returns whether native model submissions must preserve individual object transforms.
		BoolType IsCapturingGeometry() const;
#if API_OPENGL
		// Tracks native mesh buffers while bound; QOpenGLBuffer copies retain their shared GPU allocation.
		void BindGeometryMesh(const QOpenGLBuffer* vertices, const QOpenGLBuffer* indices, const Bounds* bounds = nullptr);
		// Records one native triangle draw and its actual texture/color/transform inputs.
		void CaptureGeometryDraw(Shader* nativeShader, IntType indexCount);
#endif

		// Releases inputs associated with a freed render target surface.
		void ReleaseScene(IntType targetId);

		// Captures native hardware depth and its camera before post processing changes matrices.
		BoolType CaptureScene(RealType nearDistance, RealType farDistance, const VecType& cameraPosition,
			const Matrix& jitter, RealType nativeUnitsPerBlock = 16.0, BoolType isZUp = true);

		// Runs the pack from sourceSurface and optionally keeps native transparency in the active target.
		BoolType ApplyToCurrentSurface(Surface* sourceSurface, bool preservesNativeAlpha = false);

		// Applies one pack program to the active target, replaying geometry when supplied.
		BoolType ApplyShader(Shader* stageShader, Surface* sourceSurface,
			const QVector<Surface*>& sourceColorBuffers, const QVector<ShaderPackGeometryDraw>* geometry = nullptr);

		// Returns the selected shader-pack archive path.
		QString GetArchivePath() const;

		// Returns program paths disabled by conditions during the latest archive load attempt.
		QStringList GetLastSkippedPrograms() const;

		// Returns the most recent render-time resource/type error, empty after a successful reset.
		QString GetLastRenderError() const;

		// Returns binding keys for custom textures successfully loaded from the archive.
		QStringList GetLoadedCustomTextures() const;
		// Returns custom declarations referring to Minecraft resources that remain unavailable.
		QStringList GetUnavailableCustomResources() const;
		// Returns custom uniform outputs that could not be evaluated from available frame inputs.
		QStringList GetUnavailableCustomUniforms() const;
		// Returns custom uniforms successfully evaluated for the latest frame.
		QStringList GetEvaluatedCustomUniforms() const;
		// Returns pack-supported option selections made for editor camera compatibility.
		QStringList GetEditorOptionOverrides() const;
		// Returns generated noise dimensions, or zero when the pack supplies its own noise texture.
		int GetGeneratedNoiseResolution() const;
		// Returns whether a singular temporal projection helper required a finite offscreen guard.
		bool HasFiniteProjectionGuard() const;
		// Returns loaded compute pass names and the successful dispatch count from the most recent frame.
		QStringList GetComputePrograms() const;
		IntType GetComputeDispatchCount() const;
		// Returns native draws retained for this scene and draws replayed in the latest completed geometry pass.
		IntType GetCapturedGeometryDrawCount() const;
		IntType GetRenderedGeometryDrawCount() const;

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
		// Runs actual-engine temporal/clear checks with isolated GPU targets and reports the first failure.
		static bool CheckTemporalBuffers(QString& error);
		// Checks the current real shadow map has geometry and that raw/comparison samplers read that same depth.
		bool CheckShadowBuffers(QString& error, int& occupiedPixels);
		// Checks visible water writes a closer independent depth layer while retaining opaque samples behind it.
		bool CheckWaterBuffers(QString& error, int& waterPixels, bool requiresVisibleWater = true);
		// Checks a scene point projects to the same shadow position after moving the editor camera far away.
		bool CheckShadowCameraPlacement(QString& error);
		// Samples BSL's actual GetShadow helper at fixed floor points before/after camera motion; reports applicability.
		bool CheckShadowReceiverStability(QString& error, bool& wasChecked, float& maximumDifference, float& contactShadow,
			bool requiresFixtureContact = true);
		// Reads an empty sky scene's actual depth texture; returns false if any pixel became terrain depth.
		bool CheckEmptySkyDepth(QString& error);

		// Optional test-build observer receives each completed output attachment for pixel inspection.
		std::function<void(const QString&, Surface*)> diagnosticObserver;
#endif

	private:
		// Creates an empty renderer without GPU resources.
		ShaderPackRenderer();
		// Releases programs and surfaces owned by this renderer.
		~ShaderPackRenderer();

		ShaderPackRenderer(const ShaderPackRenderer&) = delete;
		ShaderPackRenderer& operator=(const ShaderPackRenderer&) = delete;

		// Uploads the captured camera and inverse matrices to one currently bound pack program.
		void SubmitSceneUniforms(Shader* shader);
		// Uploads common frame, camera, environment, and custom expression uniforms to a bound pack program.
		void SubmitFrameUniforms(Shader* shader);
#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
		// Opens a temporary pack and checks geometry-stage output and per-draw atlas sizes; caller restores render state.
		static bool CheckArchiveGeometryStages(QString& error, Surface& source, Surface& target);
#endif
		// Returns captured environment with the declared pack celestial path applied consistently to all consumers.
		ShaderPackEnvironment GetShaderEnvironment() const;

		// Clears an attachment using the requested color with matching float/signed/unsigned GL operations.
		BoolType ClearColorSurface(Surface* surface, const QVector4D& color = QVector4D());
		// Evaluates custom expressions once per frame using actual size/camera data and available environment values.
		void EvaluateCustomUniforms(QSize size, ShaderPackUniforms::SmoothHistory& trialHistory);

#if API_OPENGL
		// Loads archive-owned textures for every supported stage and reports unavailable Minecraft resources.
		bool LoadCustomTextures(const ShaderPackSource& source, const ShaderPackProperties& properties, QString& error);
		// Finds a custom texture matching the sampler's target and current composite binding lifetime.
		const ShaderPackTexture* FindCustomTexture(const QString& samplerName, const QString& samplerType,
			const QString& programStage = "composite") const;
		// Resolves Minecraft atlas resource locations to textures retained by captured native materials.
		void UpdateNativeResourceTextures(const QVector<ShaderPackGeometryDraw>* geometry, const QString& programStage);
#endif

		Shader* finalShader = nullptr;
		Shader* geometryShader = nullptr;
		Shader* shadowShader = nullptr;
		Shader* waterShader = nullptr;
		Shader* skyShader = nullptr;
		QVector<ShaderPackGeometryDraw> skyGeometry;
		int waterBlockId = -1;
		bool isCapturingWater = false;
		ShaderPackMaterialTexture currentNormalMap;
		ShaderPackMaterialTexture currentSpecularMap;
		bool usesNormalOffsetShadowBias = false;
		int noiseResolution = 256;
		bool hasGeneratedNoise = false;
		bool hasFiniteProjectionGuard = false;
		int shadowResolution = 1024;
		float shadowDistance = 160.0f;
		float packSunPathRotation = 0.0f;
		QMatrix4x4 shadowModelView;
		QMatrix4x4 shadowCasterModelView;
		QVector3D shadowOrigin;
		QMatrix4x4 shadowProjection;
		QVector<Shader*> postShaders;
		Surface* displaySurface = nullptr;
		Surface* clearSurface = nullptr;
		IntType depthFallbackTexture = 0;
		IntType shadowFallbackTexture = 0;
		IntType albedoFallbackTexture = 0;
		IntType normalFallbackTexture = 0;
		IntType activeGeometryDepthTexture = 0;
		IntType activeWaterDepthTexture = 0;
		IntType renderedGeometryDrawCount = 0;
		IntType computeDispatchCount = 0;
		ShaderPackSceneCache sceneInputs;
		ShaderPackSceneInput* currentScene = nullptr;
		IntType currentSceneTarget = 0;
		IntType activeFrameMilliseconds = 0;
		BoolType hasReportedSceneError = false;
		BoolType isCapturingGeometry = false;
		BoolType hasNativeClouds = true;
#if API_OPENGL
		const QOpenGLBuffer* boundGeometryVertices = nullptr;
		const QOpenGLBuffer* boundGeometryIndices = nullptr;
		const Bounds* boundGeometryBounds = nullptr;
#endif
		QString archivePath;
		QStringList lastSkippedPrograms;
		QString lastRenderError;
		ShaderPackUniforms customUniforms;
		ShaderPackUniforms::Values customUniformValues;
		QStringList unavailableCustomUniforms;
#if API_OPENGL
		struct ColorTarget
		{
			// Releases every attachment surface owned by this one preview/export target.
			~ColorTarget();
			QVector<QVector<Surface*>> banks;
			ShaderPackAttachmentState attachments;
			QSize size;
			bool hasCompletedFrame = false;
			GLuint geometryDepthTexture = 0;
			QSize geometryDepthSize;
			GLuint waterDepthTexture = 0;
			QSize waterDepthSize;
			GLuint shadowDepthTexture = 0;
			QSize shadowDepthSize;
			QVector<Surface*> shadowColors;
		};
		// Replays captured native models through the pack's G-buffer program into its actual attachments/depth.
		bool RenderGeometry(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers, bool isShadow = false,
			const QVector<Surface*>* sceneColorInputs = nullptr, bool isWater = false, bool isSky = false);
		// Draws the pack's sky program on a camera-centered sphere before opaque scene geometry.
		bool RenderSky(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers);
		// Replays captured water after deferred into separate color banks, preserving opaque depth for refraction.
		bool RenderWater(Surface* source, ColorTarget& target, QVector<Surface*>& colorBuffers, ShaderPackAttachmentState& state);
		// Allocates shadow colors and replays captured models through the actual pack shadow program.
		bool RenderShadows(Surface* source, ColorTarget& target, const QVector<Surface*>& sceneColorInputs);
		// Binds current color images, dispatches one compute pass, and restores the caller's image bindings.
		bool DispatchComputeStage(Shader* shader, const QVector<Surface*>& colorBuffers);
		// Updates camera-relative light view and orthographic projection before geometry/custom expressions run.
		void UpdateShadowMatrices();
		ColorTarget* activeShadowTarget = nullptr;
		GLuint shadowComparisonSampler = 0;
		std::map<IntType, std::unique_ptr<ColorTarget>> colorTargets;
		QHash<int, ShaderPackGL::ColorFormat> colorFormats;
		QHash<int, ShaderPackProperties::BufferSize> colorSizes;
		QHash<int, ShaderPackGL::ColorFormat> shadowColorFormats;
		QHash<int, bool> colorClearEnabled;
		QHash<int, QVector4D> colorClearColors;
		QHash<const Shader*, QHash<int, bool>> stageMipmapFlags;
		QHash<const Shader*, float> alphaTestReferences;
		QSet<GLuint> generatedMipmapTextures;
		QHash<QString, QSharedPointer<ShaderPackTexture>> customTextures;
		QHash<QString, QString> nativeResourceBindings;
		QSet<int> replacedCustomAttachments;
		QHash<QString, QHash<int, bool>> bufferFlips;
		QStringList unavailableCustomResources;
#endif
	};
}
