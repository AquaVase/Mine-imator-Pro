#include "Common.hpp"

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS) && API_OPENGL

#include "ShaderPackDiagnostics.hpp"

#include "AppHandler.hpp"
#include "AppWindow.hpp"
#include "Asset/Shader.hpp"
#include "Asset/Sprite.hpp"
#include "Asset/Surface.hpp"
#include "Asset/VertexBuffer.hpp"
#include "Asset/ConnectedTextureRendering.hpp"
#include "Generated/GmlFunc.hpp"
#include "Generated/Scripts.hpp"
#include "GraphicsApiHandler.hpp"
#include "GLWidget.hpp"
#include "PrimitiveRenderer.hpp"
#include "Mesh.hpp"
#include "ShaderPackRenderer.hpp"
#include "World/World.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QVector3D>
#include <QOpenGLTexture>
#include <QOpenGLDebugLogger>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace
{
	// Converts an engine column-major matrix to Qt's matrix representation without transposition.
	QMatrix4x4 ToQtMatrix(const CppProject::Matrix& matrix)
	{
		QMatrix4x4 result;
		for (int columnIndex = 0; columnIndex < 4; columnIndex++)
		{
			for (int rowIndex = 0; rowIndex < 4; rowIndex++)
			{
				result(rowIndex, columnIndex) = static_cast<float>(matrix.m[columnIndex * 4 + rowIndex]);
			}
		}
		return result;
	}

	// Builds a block and checkerboard ground as native Z-up triangles; returns untransformed positions.
	QVector<QVector3D> CreateSceneTriangles()
	{
		QVector<QVector3D> positions;
		// Appends two triangles from an ordered quad to the shared vertex list.
		auto appendQuad = [&positions](const QVector3D& first, const QVector3D& second,
			const QVector3D& third, const QVector3D& fourth)
		{
			positions.append(first);
			positions.append(second);
			positions.append(third);
			positions.append(first);
			positions.append(third);
			positions.append(fourth);
		};
		for (int row = -128; row < 128; row += 16)
		{
			for (int column = -128; column < 128; column += 16)
			{
				appendQuad(QVector3D(column, row, 0.0f), QVector3D(column + 16, row, 0.0f),
					QVector3D(column + 16, row + 16, 0.0f), QVector3D(column, row + 16, 0.0f));
			}
		}
		const std::array<QVector3D, 8> corners = {
			QVector3D(-16.0f, -16.0f, 0.0f), QVector3D(16.0f, -16.0f, 0.0f),
			QVector3D(16.0f, 16.0f, 0.0f), QVector3D(-16.0f, 16.0f, 0.0f),
			QVector3D(-16.0f, -16.0f, 32.0f), QVector3D(16.0f, -16.0f, 32.0f),
			QVector3D(16.0f, 16.0f, 32.0f), QVector3D(-16.0f, 16.0f, 32.0f)
		};
		const std::array<std::array<int, 4>, 6> faces = {{
			{{0, 3, 2, 1}}, {{4, 5, 6, 7}}, {{0, 1, 5, 4}},
			{{1, 2, 6, 5}}, {{2, 3, 7, 6}}, {{3, 0, 4, 7}}
		}};
		for (const auto& face : faces)
		{
			appendQuad(corners[face[0]], corners[face[1]], corners[face[2]], corners[face[3]]);
		}
		return positions;
	}

	// Draws the native fixture using the engine camera, with water above or below the eye.
	bool DrawDiagnosticScene(QString& error, GLuint groundTexture, GLuint cutoutTexture, bool hasSceneGeometry, bool isUnderwaterView)
	{
		using namespace CppProject;
		GFX->SubmitBatch();
		GFX->SetDepthTest(true);
		GFX->SetDepthWrite(true);
		GFX->SetCulling(false);
		gpu_set_blendenable(false);
		GFX->ClearColor(QColor(100, 160, 220));
		GFX->ClearDepth();
		if (!hasSceneGeometry)
		{
			return true;
		}
		Shader* previousShader = GFX->shader;
		Shader shader("native_geometry_fixture", Shader::VERTEX_BUFFER, false, false);
		QString vertexSource = "attribute vec3 in_Position;\nattribute vec3 in_Normal;\nattribute vec4 in_Colour;\n"
			"attribute vec2 in_TextureCoord;\nvarying vec2 textureCoordinate;\n"
			"varying vec3 normal;\nvarying vec4 color;\n"
			"// Projects actual engine vertices and passes packed normal/color attributes.\n"
			"void main()\n{\n    normal = in_Normal;\n    color = in_Colour;\n    textureCoordinate = in_TextureCoord;\n"
			"    gl_Position = gm_Matrices[MATRIX_WORLD_VIEW_PROJECTION] * vec4(in_Position, 1.0);\n}\n";
		QString fragmentSource = "varying vec3 normal;\nvarying vec4 color;\nvarying vec2 textureCoordinate;\nuniform sampler2D uTexture;\n"
			"// Shades native fixture colors before the same meshes are replayed by the pack.\n"
			"void main()\n{\n"
			"    float lighting = 0.3 + 0.7 * abs(dot(normalize(normal), normalize(vec3(0.4, -0.5, 1.0))));\n"
			"    vec4 albedo = texture2D(uTexture, textureCoordinate) * color;\n"
			"    if (albedo.a <= 0.1)\n    {\n        discard;\n    }\n"
			"    gl_FragColor = vec4(albedo.rgb * lighting, albedo.a);\n}\n";
		shader.LoadCode(vertexSource, fragmentSource, false);
		if (!shader.IsLoaded())
		{
			error = "Native geometry fixture shader: " + shader.loadError;
			return false;
		}
		QVector<QVector3D> positions = CreateSceneTriangles();
		Mesh<Vertex> mesh;
		mesh.numVertices = positions.size();
		mesh.numIndices = positions.size();
		mesh.vertexData.Alloc(mesh.numVertices);
		mesh.indexData.Alloc(mesh.numIndices);
		for (int triangleIndex = 0; triangleIndex < positions.size(); triangleIndex += 3)
		{
			QVector3D first = positions[triangleIndex];
			QVector3D second = positions[triangleIndex + 1];
			QVector3D third = positions[triangleIndex + 2];
			QVector3D normal = QVector3D::crossProduct(second - first, third - first).normalized();
			QVector3D center = (first + second + third) / 3.0f;
			QColor color = QColor::fromRgbF(0.72, 0.36, 0.12);
			if (center.z() < 0.01f)
			{
				int cell = static_cast<int>(std::floor(center.x() / 16.0f) + std::floor(center.y() / 16.0f));
				bool hasLightCell = cell % 2 != 0;
				color = hasLightCell ? QColor::fromRgbF(0.48, 0.56, 0.28) : QColor::fromRgbF(0.16, 0.24, 0.12);
			}
			QVector3D tangent = std::abs(normal.x()) < 0.9f ? QVector3D(1.0f, 0.0f, 0.0f) : QVector3D(0.0f, 1.0f, 0.0f);
			for (int cornerIndex = 0; cornerIndex < 3; cornerIndex++)
			{
				int vertexIndex = triangleIndex + cornerIndex;
				QVector3D position = positions[vertexIndex];
				float textureU = position.x() / 16.0f;
				float textureV = position.y() / 16.0f;
				Vertex vertex(position.x(), position.y(), position.z(), normal.x(), normal.y(), normal.z(),
					GFX->QColorToInt(color), 1.0, textureU, textureV, false, false, 0.0, false);
				vertex.SetTangent(tangent.x(), tangent.y(), tangent.z());
				mesh.vertexData[vertexIndex] = vertex;
				mesh.indexData[vertexIndex] = static_cast<uint32_t>(vertexIndex);
			}
		}
		mesh.bounds = Bounds(mesh.vertexData);
		mesh.CreateBuffers();
		GFX->shader = &shader;
		shader.BeginUse();
		GFX->SetMatrix(matrix_world, Matrix::Identity());
		shader.SubmitMatrix(Shader::M, Matrix::Identity());
		shader.SubmitMatrix(Shader::V, GFX->matrixV);
		shader.SubmitMatrix(Shader::P, GFX->matrixP);
		shader.SubmitOpenGLTexture("uTexture", groundTexture);
		mesh.BeginUse();
		shader.SubmitVertices(Shader::TRIANGLE_LIST, mesh.numIndices);
		mesh.EndUse();
		// A separate texture and mesh exercise alpha holes, UV interpolation, and retained draw resources.
		Mesh<Vertex> cutoutMesh;
		cutoutMesh.numVertices = 6;
		cutoutMesh.numIndices = 6;
		cutoutMesh.vertexData.Alloc(6);
		cutoutMesh.indexData.Alloc(6);
		const QPointF cutoutCoordinates[] = {{0.0, 0.0}, {1.0, 0.0}, {1.0, 1.0}, {0.0, 0.0}, {1.0, 1.0}, {0.0, 1.0}};
		for (int vertexIndex = 0; vertexIndex < 6; vertexIndex++)
		{
			const QPointF& coordinate = cutoutCoordinates[vertexIndex];
			Vertex vertex(-64.0 + coordinate.x() * 32.0, -32.0, (1.0 - coordinate.y()) * 32.0,
				0.0, -1.0, 0.0, GFX->QColorToInt(QColor(100, 200, 70)), 1.0,
				coordinate.x(), coordinate.y(), true, false, 0.0, false);
			vertex.SetTangent(1.0, 0.0, 0.0);
			cutoutMesh.vertexData[vertexIndex] = vertex;
			cutoutMesh.indexData[vertexIndex] = static_cast<uint32_t>(vertexIndex);
		}
		cutoutMesh.bounds = Bounds(cutoutMesh.vertexData);
		cutoutMesh.CreateBuffers();
		shader.SubmitOpenGLTexture("uTexture", cutoutTexture);
		cutoutMesh.BeginUse();
		shader.SubmitVertices(Shader::TRIANGLE_LIST, cutoutMesh.numIndices);
		cutoutMesh.EndUse();
		// A shallow water plane exercises the separate water stage above an opaque textured floor.
		Mesh<Vertex> waterMesh;
		waterMesh.numVertices = 6;
		waterMesh.numIndices = 6;
		waterMesh.vertexData.Alloc(6);
		waterMesh.indexData.Alloc(6);
		float waterHeight = isUnderwaterView ? 96.0f : 3.0f;
		QPointF waterOrigin = isUnderwaterView ? QPointF(-256.0, -256.0) : QPointF(24.0, -64.0);
		float waterSize = isUnderwaterView ? 512.0f : 48.0f;
		for (int vertexIndex = 0; vertexIndex < 6; vertexIndex++)
		{
			const QPointF& coordinate = cutoutCoordinates[vertexIndex];
			QPointF position = waterOrigin + coordinate * waterSize;
			Vertex vertex(position.x(), position.y(), waterHeight,
				0.0, 0.0, 1.0, GFX->QColorToInt(QColor(80, 140, 230)), 0.6,
				coordinate.x(), coordinate.y(), false, false, 0.0, false);
			vertex.SetTangent(1.0, 0.0, 0.0);
			waterMesh.vertexData[vertexIndex] = vertex;
			waterMesh.indexData[vertexIndex] = static_cast<uint32_t>(vertexIndex);
		}
		waterMesh.bounds = Bounds(waterMesh.vertexData);
		waterMesh.CreateBuffers();
		shader.SubmitOpenGLTexture("uTexture", groundTexture);
		ShaderPackRenderer::Instance().SetWaterMaterial(true);
		waterMesh.BeginUse();
		shader.SubmitVertices(Shader::TRIANGLE_LIST, waterMesh.numIndices);
		waterMesh.EndUse();
		ShaderPackRenderer::Instance().SetWaterMaterial(false);
		shader.EndUse();
		GFX->shader = previousShader;
		gpu_set_blendenable(true);
		if (previousShader)
		{
			previousShader->BeginUse();
		}
		return true;
	}

	// Reads Photon's known sky SH/irradiance texels; returns finite coefficients and positive daylight irradiance checks.
	QJsonObject MeasureComputedSkylight(CppProject::Surface& surface)
	{
		QJsonObject result;
		if (surface.size != QSize(192, 108))
		{
			result.insert("valid", false);
			return result;
		}
		QVector<float> samples(192 * 108 * 4);
		surface.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(samples.data()));
		bool hasFiniteCoefficients = true;
		bool hasAmbientLight = false;
		QJsonArray coefficients;
		for (int coefficient = 0; coefficient < 10; coefficient++)
		{
			// Compute writes column 191 and GL rows 2..11; CopyData exposes top-to-bottom rows.
			int row = 107 - (2 + coefficient);
			int offset = (row * 192 + 191) * 4;
			QJsonArray color;
			for (int channel = 0; channel < 3; channel++)
			{
				float value = samples[offset + channel];
				hasFiniteCoefficients = hasFiniteCoefficients && std::isfinite(value);
				color.append(std::isfinite(value) ? QJsonValue(value) : QJsonValue());
				if (coefficient == 9 && std::isfinite(value) && value > 0.00001f)
				{
					hasAmbientLight = true;
				}
			}
			coefficients.append(color);
		}
		result.insert("coefficientsAndUpIrradiance", coefficients);
		result.insert("valid", hasFiniteCoefficients && hasAmbientLight);
		return result;
	}

	// Reads floating point output and returns finite/black-pixel statistics for smoke checks.
	QJsonObject MeasureOutput(CppProject::Surface& surface)
	{
		int pixelCount = surface.size.width() * surface.size.height();
		std::vector<float> samples(static_cast<size_t>(pixelCount) * 4);
		if (surface.frameBuffer->hdr)
		{
			surface.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(samples.data()));
		}
		else
		{
			// Native preview/export targets use byte storage; normalize bytes before applying float statistics.
			std::vector<uchar> byteSamples(samples.size());
			surface.frameBuffer->CopyData(true, byteSamples.data());
			for (size_t sampleIndex = 0; sampleIndex < samples.size(); sampleIndex++)
			{
				samples[sampleIndex] = static_cast<float>(byteSamples[sampleIndex]) / 255.0f;
			}
		}
		int nonfinitePixels = 0;
		QJsonArray channelStatistics;
		std::array<int, 4> nanSamples = {};
		std::array<int, 4> positiveInfinitySamples = {};
		std::array<int, 4> negativeInfinitySamples = {};
		std::array<float, 4> channelMinimum;
		std::array<float, 4> channelMaximum;
		channelMinimum.fill(std::numeric_limits<float>::max());
		channelMaximum.fill(std::numeric_limits<float>::lowest());
		int blackPixels = 0;
		int displayBlackPixels = 0;
		double luminanceSum = 0.0;
		float minimumValue = std::numeric_limits<float>::max();
		float maximumValue = std::numeric_limits<float>::lowest();
		for (int pixelIndex = 0; pixelIndex < pixelCount; pixelIndex++)
		{
			int offset = pixelIndex * 4;
			bool isFinite = true;
			float maximumMagnitude = 0.0f;
			bool hasDisplayColor = false;
			for (int channelIndex = 0; channelIndex < 4; channelIndex++)
			{
				float value = samples[offset + channelIndex];
				if (std::isnan(value))
				{
					nanSamples[channelIndex]++;
				}
				else if (std::isinf(value))
				{
					if (value > 0.0f)
					{
						positiveInfinitySamples[channelIndex]++;
					}
					else
					{
						negativeInfinitySamples[channelIndex]++;
					}
				}
				isFinite = isFinite && std::isfinite(value);
				if (std::isfinite(value))
				{
					channelMinimum[channelIndex] = std::min(channelMinimum[channelIndex], value);
					channelMaximum[channelIndex] = std::max(channelMaximum[channelIndex], value);
				}
				if (channelIndex < 3 && std::isfinite(value))
				{
					minimumValue = std::min(minimumValue, value);
					maximumValue = std::max(maximumValue, value);
					maximumMagnitude = std::max(maximumMagnitude, std::abs(value));
					// Match FrameBuffer::CopyColorData's clamp/truncation when exporting an 8-bit PNG.
					int displayChannel = static_cast<int>(std::clamp(value, 0.0f, 1.0f) * 255.0f);
					hasDisplayColor = hasDisplayColor || displayChannel > 0;
				}
			}
			if (!isFinite)
			{
				nonfinitePixels++;
				continue;
			}
			if (maximumMagnitude < 0.00001f)
			{
				blackPixels++;
			}
			if (!hasDisplayColor)
			{
				displayBlackPixels++;
			}
			luminanceSum += samples[offset] * 0.2126 + samples[offset + 1] * 0.7152 + samples[offset + 2] * 0.0722;
		}
		QJsonObject result;
		for (int channelIndex = 0; channelIndex < 4; channelIndex++)
		{
			QJsonObject channel;
			channel.insert("nanSamples", nanSamples[channelIndex]);
			channel.insert("positiveInfinitySamples", positiveInfinitySamples[channelIndex]);
			channel.insert("negativeInfinitySamples", negativeInfinitySamples[channelIndex]);
			if (channelMinimum[channelIndex] <= channelMaximum[channelIndex])
			{
				channel.insert("minimum", channelMinimum[channelIndex]);
				channel.insert("maximum", channelMaximum[channelIndex]);
			}
			channelStatistics.append(channel);
		}
		result.insert("channels", channelStatistics);
		result.insert("nonfinitePixels", nonfinitePixels);
		result.insert("blackPixelRatio", static_cast<double>(blackPixels) / pixelCount);
		result.insert("displayBlackPixelRatio", static_cast<double>(displayBlackPixels) / pixelCount);
		result.insert("meanLuminance", luminanceSum / pixelCount);
		result.insert("finitePixels", pixelCount - nonfinitePixels);
		if (minimumValue <= maximumValue)
		{
			result.insert("minimumRgb", minimumValue);
			result.insert("maximumRgb", maximumValue);
		}
		return result;
	}

	// Verifies the engine quad, UVs, camera water uniform, and caller matrices on the supplied surfaces.
	bool CheckFullscreenCoordinates(CppProject::ShaderPackRenderer& renderer, CppProject::Surface& input,
		CppProject::Surface& output, bool isUnderwaterView, QString& error)
	{
		using namespace CppProject;
		Matrix previousModel = GFX->matrixM;
		Matrix previousView = GFX->matrixV;
		Matrix previousProjection = GFX->matrixP;
		QString fragmentSource = "#version 330 compatibility\nvarying vec2 uv;\n"
			"uniform float viewWidth;\nuniform float viewHeight;\nuniform int isEyeInWater;\n"
			"// Compares interpolated pack coordinates against actual framebuffer pixel centers.\n"
			"void main()\n{\n"
			"    vec2 expectedUv = gl_FragCoord.xy / vec2(viewWidth, viewHeight);\n"
			"    bool isMatching = all(lessThan(abs(uv - expectedUv), vec2(0.00001)));\n"
			"    gl_FragColor = isMatching ? vec4(0.25, 0.5, 0.75, float(isEyeInWater)) : vec4(1.0, 0.0, 0.0, 1.0);\n}\n";
		for (int probeMode = 0; probeMode < 3; probeMode++)
		{
			bool usesLegacyTransform = probeMode == 1;
			QString vertexSource = "#version 330 compatibility\nvarying vec2 uv;\n"
				"// Exercises either pack-owned clip conversion or OptiFine's fixed-function transform.\n"
				"void main()\n{\n    uv = gl_MultiTexCoord0.xy;\n";
			if (usesLegacyTransform)
			{
				vertexSource += "    gl_Position = ftransform();\n}\n";
			}
			else
			{
				vertexSource += "    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
			}
			QString geometrySource;
			if (probeMode == 2)
			{
				vertexSource.replace(QRegularExpression("\\buv\\b"), "vertexUv");
				geometrySource = "layout(triangles) in;\nlayout(triangle_strip, max_vertices=3) out;\n"
					"in vec2 vertexUv[];\nout vec2 uv;\n"
					"// Relays coordinates through a real geometry stage, checking loader stage selection and linking.\n"
					"void main()\n{\n    for (int vertexIndex = 0; vertexIndex < 3; vertexIndex++)\n    {\n"
					"        gl_Position = gl_in[vertexIndex].gl_Position;\n        uv = vertexUv[vertexIndex];\n"
					"        EmitVertex();\n    }\n    EndPrimitive();\n}\n";
			}
			Shader shader("shaderpack_coordinate_probe", Shader::PRIMITIVE, false, false);
			shader.LoadPackCode(vertexSource, fragmentSource, false, geometrySource);
			if (!shader.IsLoaded())
			{
				error = "Coordinate probe compilation: " + shader.loadError;
				return false;
			}
			GFX->ClearColor(QColor(0, 0, 0, 0));
			if (!renderer.ApplyShader(&shader, &input, {}))
			{
				error = "Coordinate probe draw failed: " + renderer.GetLastRenderError();
				return false;
			}
			int pixelCount = output.size.width() * output.size.height();
			std::vector<float> pixels(static_cast<size_t>(pixelCount) * 4);
			output.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(pixels.data()));
			const float expected[] = {0.25f, 0.5f, 0.75f, isUnderwaterView ? 1.0f : 0.0f};
			for (int sampleIndex = 0; sampleIndex < pixelCount * 4; sampleIndex++)
			{
				float value = pixels[sampleIndex];
				if (!std::isfinite(value) || std::abs(value - expected[sampleIndex % 4]) > 0.00001f)
				{
					QString mode = usesLegacyTransform ? "legacy ftransform" : "explicit clip conversion";
					error = "Fullscreen coordinates or camera water uniform differ in " + mode + ".";
					return false;
				}
			}
		}
		if (GFX->matrixM != previousModel || GFX->matrixV != previousView || GFX->matrixP != previousProjection)
		{
			error = "Fullscreen pack drawing changed native caller matrices.";
			return false;
		}
		return true;
	}

	// Checks that magnified floating color buffers interpolate even with native texture filtering disabled.
	bool CheckColorFiltering(CppProject::ShaderPackRenderer& renderer, CppProject::Surface& output, QString& error)
	{
		using namespace CppProject;
		Surface input(QSize(2, 1), false, true);
		const float sourcePixels[] = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
		GLint previousTexture = 0;
		GFX->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
		GFX->glBindTexture(GL_TEXTURE_2D, input.frameBuffer->GetColorTexId());
		GFX->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 1, GL_RGBA, GL_FLOAT, sourcePixels);
		GFX->glBindTexture(GL_TEXTURE_2D, previousTexture);
		Shader shader("color_filter_probe", Shader::PRIMITIVE, false, false);
		QString vertex = "varying vec2 uv;\n// Uses real interpolated post coordinates.\n"
			"void main()\n{\n    uv = gl_MultiTexCoord0.xy;\n"
			"    gl_Position = vec4(gl_Vertex.xy * 2.0 - 1.0, 0.0, 1.0);\n}\n";
		QString fragment = "varying vec2 uv;\nuniform sampler2D colortex0;\n"
			"// Exposes actual production color-buffer minification and magnification.\n"
			"void main()\n{\n    gl_FragColor = texture2D(colortex0, uv);\n}\n";
		shader.LoadPackCode(vertex, fragment);
		if (!shader.IsLoaded())
		{
			error = shader.loadError;
			return false;
		}
		bool previousFilter = GFX->texFilter;
		GFX->texFilter = false;
		bool hasRendered = renderer.ApplyShader(&shader, &input, {&input});
		GFX->texFilter = previousFilter;
		if (!hasRendered)
		{
			error = renderer.GetLastRenderError();
			return false;
		}
		std::vector<float> pixels(static_cast<size_t>(output.size.width()) * output.size.height() * 4);
		output.frameBuffer->CopyData(true, reinterpret_cast<uchar*>(pixels.data()));
		for (int column = 0; column < output.size.width(); column++)
		{
			float coordinate = (static_cast<float>(column) + 0.5f) / output.size.width();
			float expected = std::clamp(coordinate * 2.0f - 0.5f, 0.0f, 1.0f);
			if (std::abs(pixels[column * 4] - expected) > 0.003f)
			{
				error = "Pack color-buffer interpolation inherited nearest filtering from native block textures.";
				return false;
			}
		}
		return true;
	}

	// Drains and reports GL errors from the just-completed operation without printing large logs.
	QJsonArray ReadGraphicsErrors()
	{
		QJsonArray errors;
		CppProject::GraphicsApiHandler* graphics = CppProject::GraphicsApiHandler::handler;
		for (int errorIndex = 0; errorIndex < 32; errorIndex++)
		{
			GLenum error = graphics->glGetError();
			if (error == GL_NO_ERROR)
			{
				break;
			}
			errors.append(static_cast<int>(error));
		}
		return errors;
	}
}

namespace CppProject
{
	// Loads application assets and a modern project in memory; no window, network request, or project save is performed.
	void LoadDiagnosticProject(const QString& projectPath)
	{
		QFile projectFile(projectPath);
		if (!projectFile.open(QIODevice::ReadOnly))
		{
			throw QString("Could not read the diagnostic project: ") + projectPath;
		}
		QJsonObject projectRoot = QJsonDocument::fromJson(projectFile.readAll()).object();
		int format = projectRoot.value("format").toInt(-1);
		if (format < e_project_FORMAT_110_PRE_1 || format > project_format)
		{
			throw QString("Project diagnostics require a supported modern JSON .miproject without format conversion.");
		}

		App->mainWindow = new AppWindow(0);
		App->currentWindow = App->mainWindow;
		App->mouseWindow = App->mainWindow;
		Surface* windowSurface = new Surface(QSize(1280, 720));
		App->mainWindow->glWidget->swapchain[0] = windowSurface;
		GFX->surface = windowSurface;
		windowSurface->BeginUse();
		app* application = new app;
		ScopeAny scope(application->id);
		app_event_create(scope);
		if (application->startup_error || application->window_state != "load_assets")
		{
			throw QString("Project diagnostics could not start loading the installed Minecraft assets.");
		}
		global::current_step = 5;
		QElapsedTimer loadTimer;
		loadTimer.start();
		while (global::load_assets_stage != "done")
		{
			if (loadTimer.elapsed() > 120000 || !minecraft_assets_load())
			{
				throw QString("Minecraft asset loading failed or timed out at: ") + global::load_assets_stage;
			}
		}

		// Reuse normal interface data initialization without restoring visible windows or starting update HTTP requests.
		app_startup_shortcut_bar();
		app_startup_interface_bench();
		app_startup_interface_timeline();
		app_startup_interface_export();
		app_startup_interface_menus();
		app_startup_interface_settings_menus();
		app_startup_interface_popups();
		app_startup_interface_panels();
		app_startup_interface_tabs();
		app_startup_interface_toolbar();
		app_startup_interface_views();
		app_startup_interface_world_import();
		app_startup_interface_context_menu();
		togglebutton_reset(scope);
		textbox_startup();
		history_startup();
		textfield_group_reset(scope);
		background_ground_startup();
		background_sky_startup();
		application->window_state = "";
		if (!project_load(scope, { StringType(projectPath) }))
		{
			throw QString("The diagnostic project could not be loaded.");
		}
		while (ds_priority_size(global::load_queue) > 0)
		{
			if (loadTimer.elapsed() > 240000)
			{
				throw QString("Project resource loading timed out.");
			}
			Object* loadingPopup = Obj(application->popup_loading);
			IntType resourceId = loadingPopup->GetIntRef(M_load_object);
			IntType scriptId = loadingPopup->GetIntRef(M_load_script);
			script_execute(ScopeAny(resourceId), { scriptId });
		}
		application->window_busy = "";
		app_update_animate(scope);
	}

	// Renders generated/cached scenery through the production CTM entry point and samples all three channels.
	bool CheckDynamicConnectedTextures(const QString& directory, QString& error)
	{
		using namespace CppProject;
		auto source = Builder::CreateConnectedTextureFixture(error);
		if (!source)
		{
			return false;
		}
		auto logs = Builder::CreateConnectedTextureFixture(error, "oak_log");
		if (!logs)
		{
			return false;
		}
		auto wall = Builder::CreateConnectedTextureFixture(error, "stone", Builder::ConnectedTextureFixture::Wall);
		auto cross = Builder::CreateConnectedTextureFixture(error, "stone", Builder::ConnectedTextureFixture::Cross);
		if (!wall || !cross)
		{
			return false;
		}
		std::array<VertexBuffer*, 4> sourceBuffers = {source.get(), logs.get(), wall.get(), cross.get()};
		std::array<QByteArray, 4> originalGeometry;
		for (int bufferIndex = 0; bufferIndex < 4; bufferIndex++)
		{
			QDataStream originalStream(&originalGeometry[bufferIndex], QIODevice::WriteOnly);
			sourceBuffers[bufferIndex]->Write(originalStream);
		}
		QString logTopTexture;
		const auto* minecraft = ObjType(obj_minecraft_assets, global::mc_assets);
		for (const auto& face : logs->ConnectedFaces())
		{
			if (face.face == quint8(ConnectedTextureRules::Face::Up))
			{
				logTopTexture = DsList(minecraft->block_texture_list).Value(face.textureSlot).ToStr().QStr();
				logTopTexture.remove(" opaque");
				logTopTexture.remove(" noalpha");
				if (face.blockState.name != "minecraft:oak_log" || face.blockState.properties.value("axis") != "y")
				{
					error = "The cached log fixture has name " + face.blockState.name + ", axis " +
						face.blockState.properties.value("axis") + ", properties " + face.blockState.properties.keys().join(", ");
					return false;
				}
				break;
			}
		}
		if (logTopTexture.isEmpty())
		{
			error = "The log fixture has no top texture for conditional CTM fallback checks.";
			return false;
		}
		QDir pack(directory);
		QString tileRoot = pack.filePath("assets/minecraft/optifine/ctm/stone");
		QString rulePath = tileRoot + "/stone.properties";
		Shader probe("connected_texture_probe", Shader::VERTEX_BUFFER, false, false);
		QString vertex = "attribute vec3 in_Position;\nattribute vec2 in_TextureCoord;\nvarying vec2 tileUv;\n"
			"// Projects the production scenery vertices while retaining their selected tile coordinates.\n"
			"void main()\n{\n    tileUv = in_TextureCoord;\n"
			"    gl_Position = gm_Matrices[MATRIX_WORLD_VIEW_PROJECTION] * vec4(in_Position, 1.0);\n}\n";
		QString fragment = "varying vec2 tileUv;\nuniform sampler2D uTexture;\nuniform sampler2D uTextureMaterial;\n"
			"uniform sampler2D uTextureNormal;\nuniform int uProbeChannel;\n"
			"// Exposes each native bound channel directly to GPU readback.\n"
			"void main()\n{\n    vec4 result = texture2D(uTexture, tileUv);\n"
			"    if (uProbeChannel == 1)\n    {\n        result = texture2D(uTextureMaterial, tileUv);\n    }\n"
			"    if (uProbeChannel == 2)\n    {\n        result = texture2D(uTextureNormal, tileUv);\n    }\n"
			"    gl_FragColor = result;\n}\n";
		probe.LoadCode(vertex, fragment, false);
		if (!probe.IsLoaded())
		{
			error = "Connected texture probe shader: " + probe.loadError;
			return false;
		}
		// In-memory probes bypass Shader::Load, which normally stores native UV and repeat uniform handles.
		probe.uvRectUniform = probe.uniforms[probe.GetUniformIndex("_uUvRect")];
		probe.texRepeatUniform = probe.uniforms[probe.GetUniformIndex("_uTexRepeat")];
		obj_shader shaderObject;
		shaderObject.shader = probe.id;
		shaderObject.sampler_map = ds_map_create();
		shaderObject.uniform_map = ds_map_create();
		const StringType samplers[3] = {"uTexture", "uTextureMaterial", "uTextureNormal"};
		for (const StringType& name : samplers)
		{
			DsMap(shaderObject.sampler_map)[name] = probe.GetSamplerIndex(name);
		}
		Shader* previousShader = GFX->shader;
		VarType previousObject = global::render_shader_obj;
		Matrix previousModel = GFX->matrixM;
		Matrix previousView = GFX->matrixV;
		Matrix previousProjection = GFX->matrixP;
		BoolType previousCulling = GFX->culling;
		BoolType previousDepthTest = GFX->depthTest;
		BoolType previousDepthWrite = GFX->depthMask;
		BoolType previousSurface = global::shader_texture_surface;
		Surface target(QSize(96, 96), true, false);
		bool hasTarget = false;
		// Restores graphics globals and releases probe maps before returning to saved-project rendering.
		auto restore = qScopeGuard([&]
		{
			submit_batch();
			if (hasTarget)
			{
				target.EndUse();
			}
			probe.EndUse();
			GFX->shader = previousShader;
			global::render_shader_obj = previousObject;
			global::shader_texture_surface = previousSurface;
			GFX->SetMatrix(matrix_world, previousModel);
			GFX->SetMatrix(matrix_view, previousView);
			GFX->SetMatrix(matrix_projection, previousProjection);
			GFX->SetCulling(previousCulling);
			GFX->SetDepthTest(previousDepthTest);
			GFX->SetDepthWrite(previousDepthWrite);
			if (previousShader)
			{
				previousShader->BeginUse();
			}
			ds_map_destroy(shaderObject.sampler_map);
			ds_map_destroy(shaderObject.uniform_map);
		});
		constexpr int methodCount = 13;
		const QString modes[methodCount] = {"repeat", "horizontal", "vertical", "ctm", "fixed", "h+v", "v+h", "top", "h+v", "v+h", "random", "ctm_compact", "overlay_fixed"};
		const int tileCounts[methodCount] = {6, 4, 4, 47, 1, 7, 7, 2, 7, 7, 3, 5, 1};
		const int expectedTiles[methodCount][9] = {
			{4, 5, 3, 1, 2, 0, 4, 5, 3}, {0, 1, 2, 0, 1, 2, 0, 1, 2},
			{2, 2, 2, 1, 1, 1, 0, 0, 0}, {13, 14, 15, 25, 26, 27, 37, 38, 39}, {0, 0, 0, 0, 0, 0, 0, 0, 0},
			{-1, 4, -1, 2, 1, 0, -1, 6, -1}, {-1, 0, -1, 6, 1, 4, -1, 2, -1}, {0, 0, 0, 0, 0, 0, 1, 1, 1},
			{-1, 4, -1, 2, 1, 3, -1, 6, -1}, {-1, 3, -1, 6, 1, 4, -1, 2, -1},
			{1, 1, 1, 2, 2, 0, 1, 2, 2}, {0, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0, 0, 0}
		};
		const QByteArray predicates[7] = {
			"matchBlocks=minecraft:oak_log:axis=y\n",
			"matchBlocks=oak_log:axis=x\n",
			"matchBlocks=oak_log:axis=y\nheights=5\n",
			"matchBlocks=oak_log:axis=y\nheights=6\n",
			"matchBlocks=oak_log:axis=y\nmatchTiles=stone\n",
			"matchBlocks=example:oak_log\n",
			"matchBlocks=oak_log:axis=x,y\nheights=(-64)-5\n"
		};
		const bool hasPredicateMatch[7] = {true, false, true, false, false, false, true};
		const QString suffixes[3] = {".png", "_s.png", "_n.png"};
		QImage mixedNormalImage(1, 1, QImage::Format_RGBA8888);
		QColor mixedNormalColor(16, 224, 112);
		mixedNormalImage.fill(mixedNormalColor);
		Sprite mixedNormal(mixedNormalImage, QPoint());
		// Encodes tile identity differently in each channel, making incorrect companion bindings visible.
		auto tileColor = [](int tile, int channel)
		{
			if (channel == 0)
			{
				return QColor(40 + 3 * tile, 70 + 2 * tile, 90 + tile);
			}
			if (channel == 1)
			{
				return QColor(50 + tile, 180 - 2 * tile, 30 + 3 * tile);
			}
			return QColor(128 + tile % 5, 128 + tile % 7, 220);
		};
		for (int mode = 0; mode < methodCount + 7; mode++)
		{
			bool hasPredicate = mode >= methodCount;
			bool hasVerticalPlane = mode >= 5 && mode < 10;
			bool hasTopRule = mode == 7;
			bool hasOriginalAlias = mode == 8 || mode == 9;
			bool hasRandomRule = mode == 10;
			bool hasCompactRule = mode == 11;
			bool hasOverlayRule = mode == 12;
			VertexBuffer* activeSource = source.get();
			if (hasPredicate)
			{
				activeSource = logs.get();
			}
			else if (hasVerticalPlane)
			{
				activeSource = hasTopRule ? wall.get() : cross.get();
			}
			int tileCount = hasPredicate ? 2 : tileCounts[mode];
			QString label = hasPredicate ? "block predicate " + QString::number(mode - methodCount) : modes[mode];
			if (hasOriginalAlias)
			{
				label += " with original icon";
			}
			QByteArray contents;
			if (hasPredicate || hasTopRule)
			{
				contents = hasTopRule ? QByteArray("method=top\nmatchTiles=stone\ntiles=0\n") :
					"method=fixed\nfaces=all\ntiles=0\n" + predicates[mode - methodCount];
				QByteArray fallbackTexture = hasTopRule ? QByteArray("stone") : logTopTexture.toUtf8();
				QByteArray fallback = "method=fixed\nmatchTiles=" + fallbackTexture + "\ntiles=1\n";
				QFile fallbackFile(tileRoot + "/z_fallback.properties");
				if (!fallbackFile.open(QIODevice::WriteOnly | QIODevice::Truncate) || fallbackFile.write(fallback) != fallback.size())
				{
					error = "Could not write the conditional CTM fallback.";
					return false;
				}
			}
			else if (hasRandomRule)
			{
				QFile::remove(tileRoot + "/z_fallback.properties");
				contents = "method=random\nmatchTiles=stone\ntiles=0-2\nweights=1,3,2\nrandomLoops=2\n";
			}
			else if (hasCompactRule)
			{
				QFile::remove(tileRoot + "/z_fallback.properties");
				contents = "method=ctm_compact\nmatchTiles=stone\nfaces=top\ntiles=0-4\n";
			}
			else if (hasOverlayRule)
			{
				QFile::remove(tileRoot + "/z_fallback.properties");
				contents = "method=overlay_fixed\nmatchTiles=stone\ntiles=0\nlayer=cutout\n";
			}
			else
			{
				QFile::remove(tileRoot + "/z_fallback.properties");
				QByteArray faces = hasVerticalPlane ? QByteArray("north") : QByteArray("top");
				QByteArray tileList = hasOriginalAlias ? QByteArray("textures/block/stone 1-6") :
					QByteArray("0-") + QByteArray::number(tileCount - 1);
				contents = "method=" + modes[mode].toUtf8() + "\nmatchTiles=stone\nfaces=" + faces + "\ntiles=" + tileList + "\n";
			}
			if (mode == 0)
			{
				contents += "width=3\nheight=2\n";
			}
			QFile ruleFile(rulePath);
			if (!ruleFile.open(QIODevice::WriteOnly | QIODevice::Truncate) || ruleFile.write(contents) != contents.size())
			{
				error = "Could not write the dynamic CTM fixture.";
				return false;
			}
			ruleFile.close();
			QString originalTextureRoot = pack.filePath("assets/minecraft/textures/block");
			if (hasOriginalAlias && !pack.mkpath("assets/minecraft/textures/block"))
			{
				error = "Could not create the original-icon CTM fixture.";
				return false;
			}
			for (int tile = 0; tile < tileCount; tile++)
			{
				for (int channel = 0; channel < 3; channel++)
				{
					QImage image(4, 4, QImage::Format_RGBA8888);
					image.fill(tileColor(tile, channel));
					if (!image.save(tileRoot + "/" + QString::number(tile) + suffixes[channel]))
					{
						error = "Could not write a dynamic CTM tile.";
						return false;
					}
					if (hasOriginalAlias && tile == 0 && !image.save(originalTextureRoot + "/stone" + suffixes[channel]))
					{
						error = "Could not write an original-icon CTM channel.";
						return false;
					}
				}
			}
			obj_resource resource;
			res_load_pack_block_textures(ScopeAny(resource.id));
			std::array<IntType, 3> atlases = {resource.block_sheet_texture, resource.block_sheet_texture_material, resource.block_sheet_tex_normal};
			// Simulate extraction cleanup before rendering; decoded tiles must remain available on the resource.
			for (int tile = 0; tile < tileCount; tile++)
			{
				for (const QString& suffix : suffixes)
				{
					QFile::remove(tileRoot + "/" + QString::number(tile) + suffix);
				}
			}
			for (const QString& suffix : suffixes)
			{
				QFile::remove(originalTextureRoot + "/stone" + suffix);
			}
			GFX->shader = &probe;
			probe.BeginUse();
			global::render_shader_obj = shaderObject.id;
			global::shader_texture_surface = false;
			hasTarget = target.BeginUse();
			if (!hasTarget)
			{
				error = "Could not bind the dynamic CTM GPU target.";
				return false;
			}
			// Use a right-handed GL probe camera so the orthographic near/far planes enclose the stone surface.
			QMatrix4x4 probeView;
			if (hasVerticalPlane)
			{
				probeView.lookAt(QVector3D(24, -80, 24), QVector3D(24, 0, 24), QVector3D(0, 0, 1));
			}
			else
			{
				probeView.lookAt(QVector3D(24, 24, 80), QVector3D(24, 24, 0), QVector3D(0, 1, 0));
			}
			Matrix view;
			for (int component = 0; component < 16; component++)
			{
				view.m[component] = probeView.constData()[component];
			}
			Matrix projection = Matrix::Ortho(-24, 24, -24, 24, 1, 160);
			GFX->SetMatrix(matrix_world, Matrix::Identity());
			GFX->SetMatrix(matrix_view, view);
			GFX->SetMatrix(matrix_projection, projection);
			GFX->UpdateFrustum();
			GFX->SetCulling(false);
			GFX->SetDepthTest(true);
			GFX->SetDepthWrite(true);
			probe.SubmitMatrix(Shader::M, Matrix::Identity());
			probe.SubmitMatrix(Shader::V, view);
			probe.SubmitMatrix(Shader::P, projection);
			QMatrix4x4 viewProjection = ToQtMatrix(projection) * ToQtMatrix(view);
			for (int sample = 0; sample < 5; sample++)
			{
				int channel = std::min(sample, 2);
				IntType normalAtlas = sample == 3 ? mixedNormal.id : atlases[2];
				GFX->ClearColor(Qt::black);
				GFX->ClearDepth();
				probe.SubmitInt(probe.GetUniformIndex("uProbeChannel"), channel);
				render_set_texture(atlases[0]);
				render_set_texture(atlases[1], "Material");
				render_set_texture(normalAtlas, "Normal");
				ctm_render_vbuffer(activeSource->id, atlases[0], atlases[1], normalAtlas);
				submit_batch();
				QImage output = target.ToImage();
				if (hasCompactRule)
				{
					continue;
				}
				for (int cell = 0; cell < 9; cell++)
				{
					QVector4D point(8 + (cell % 3) * 16, 8 + (cell / 3) * 16, 16, 1);
					if (hasVerticalPlane)
					{
						point = QVector4D(8 + (cell % 3) * 16, 0, 8 + (cell / 3) * 16, 1);
					}
					QVector4D clip = viewProjection * point;
					int pixelX = static_cast<int>((clip.x() / clip.w() + 1) * 48);
					int pixelY = static_cast<int>((1 - clip.y() / clip.w()) * 48);
					QColor actual = output.pixelColor(pixelX, pixelY);
					int expectedTile = 0;
					if (hasPredicate)
					{
						expectedTile = hasPredicateMatch[mode - methodCount] ? 0 : 1;
					}
					else
					{
						expectedTile = expectedTiles[mode][cell];
					}
					QColor expected = expectedTile < 0 ? QColor(Qt::black) : tileColor(expectedTile, channel);
					if (sample == 3 && expectedTile >= 0)
					{
						expected = mixedNormalColor;
					}
					if (std::abs(actual.red() - expected.red()) > 1 || std::abs(actual.green() - expected.green()) > 1 ||
						std::abs(actual.blue() - expected.blue()) > 1)
					{
						error = "Dynamic CTM GPU mismatch: " + label + ", channel " + QString::number(channel) +
							", cell " + QString::number(cell) + ", got " + actual.name() + ", expected " + expected.name();
						return false;
					}
				}
			}
			bool expectsReplacement = !hasPredicate || hasPredicateMatch[mode - methodCount];
			bool hasReplacement = activeSource->connectedDrawCache && activeSource->connectedDrawCache->groups.size() > 1;
			if (hasReplacement != expectsReplacement)
			{
				error = "Dynamic CTM rendering bypassed its per-resource draw layout.";
				return false;
			}
			target.EndUse();
			hasTarget = false;
			probe.EndUse();
		}
		for (int bufferIndex = 0; bufferIndex < 4; bufferIndex++)
		{
			QByteArray finalGeometry;
			QDataStream finalStream(&finalGeometry, QIODevice::WriteOnly);
			sourceBuffers[bufferIndex]->Write(finalStream);
			if (finalGeometry != originalGeometry[bufferIndex])
			{
				error = "Connected texture resource switching modified the shared source geometry.";
				return false;
			}
		}
		return true;
	}

	// Loads one temporary fixed CTM rule and checks the sampled atlas tile in all three material channels.
	bool CheckFixedConnectedTexture(QString& error, bool& hasDynamicTextures)
	{
		hasDynamicTextures = false;
		QTemporaryDir fixture;
		QDir pack(fixture.path());
		QString tileDirectory = "assets/minecraft/optifine/ctm/stone";
		if (!fixture.isValid() || !pack.mkpath(tileDirectory))
		{
			error = "Could not create the fixed CTM fixture.";
			return false;
		}
		QString tileRoot = pack.filePath(tileDirectory + "/tile");
		QByteArray rule = "method=fixed\nmatchTiles=minecraft:block/stone\ntiles=./tile.png\nfaces=all\n";
		QFile ruleFile(pack.filePath(tileDirectory + "/stone.properties"));
		if (!ruleFile.open(QIODevice::WriteOnly) || ruleFile.write(rule) != rule.size())
		{
			error = "Could not write the fixed CTM rule.";
			return false;
		}
		ruleFile.close();
		const QStringList suffixes = {"", "_s", "_n"};
		const QColor colors[] = {QColor(36, 197, 81), QColor(37, 91, 67), QColor(117, 153, 244)};
		for (int channel = 0; channel < suffixes.size(); channel++)
		{
			QImage image(4, 4, QImage::Format_RGBA8888);
			image.fill(colors[channel]);
			if (!image.save(tileRoot + suffixes[channel] + ".png"))
			{
				error = "Could not save the CTM fixture tile.";
				return false;
			}
		}
		StringType originalAssetsDirectory = global::load_assets_dir;
		auto restore = qScopeGuard([&] { global::load_assets_dir = originalAssetsDirectory; });
		global::load_assets_dir = StringType(fixture.path() + "/");
		obj_resource resource;
		res_load_pack_block_textures(ScopeAny(resource.id));
		obj_minecraft_assets* assets = ObjType(obj_minecraft_assets, global::mc_assets);
		IntType stoneSlot = ds_list_find_index(assets->block_texture_list, StringType("block/stone"));
		if (stoneSlot < 0)
		{
			error = "The installed Minecraft assets have no stone tile for the CTM probe.";
			return false;
		}
		const IntType atlasIds[] = {resource.block_sheet_texture, resource.block_sheet_texture_material, resource.block_sheet_tex_normal};
		// The native static block sheet uses 32 columns of square tiles.
		constexpr int sheetColumns = 32;
		for (int channel = 0; channel < suffixes.size(); channel++)
		{
			Sprite* atlas = FindSprite(atlasIds[channel]);
			if (!atlas)
			{
				error = "The fixed CTM fixture did not produce its block atlas.";
				return false;
			}
			int tileSize = atlas->size.width() / sheetColumns;
			int pixelX = (stoneSlot % sheetColumns) * tileSize + tileSize / 2;
			int pixelY = (stoneSlot / sheetColumns) * tileSize + tileSize / 2;
			if (atlas->GetPixel(0, QPoint(pixelX, pixelY)) != colors[channel])
			{
				error = "The fixed CTM tile was not copied into atlas channel " + QString::number(channel) + ".";
				return false;
			}
		}
		hasDynamicTextures = CheckDynamicConnectedTextures(fixture.path(), error);
		return true;
	}

	// Runs the saved project through both native rendering entry points and records actual pack outputs and errors.
	QJsonArray CheckDiagnosticProject(const QString& projectPath, const QStringList& archives,
		const QDir& outputDirectory, QSize outputSize, int frameCount, QJsonObject& report, QString& error)
	{
		QJsonArray results;
		try
		{
			LoadDiagnosticProject(projectPath);
			bool hasVerifiedSmartLeaves = Builder::CheckSmartLeaves(error);
			report.insert("smartLeavesVerified", hasVerifiedSmartLeaves);
			if (!hasVerifiedSmartLeaves)
			{
				return results;
			}
			bool hasVerifiedDynamicTiles = false;
			bool hasVerifiedFixedTiles = CheckFixedConnectedTexture(error, hasVerifiedDynamicTiles);
			report.insert("fixedConnectedTexturesVerified", hasVerifiedFixedTiles);
			report.insert("dynamicConnectedTexturesVerified", hasVerifiedDynamicTiles);
			if (!hasVerifiedFixedTiles || !hasVerifiedDynamicTiles)
			{
				return results;
			}
			app* application = global::_app;
			ScopeAny scope(application->id);
			ShaderPackRenderer& renderer = ShaderPackRenderer::Instance();
			QOpenGLDebugLogger graphicsLogger;
			QJsonArray graphicsMessages;
			if (graphicsLogger.initialize())
			{
				QObject::connect(&graphicsLogger, &QOpenGLDebugLogger::messageLogged,
					[&graphicsMessages](const QOpenGLDebugMessage& message)
					{
						if (message.type() == QOpenGLDebugMessage::ErrorType)
						{
							graphicsMessages.append(message.message());
						}
					});
				graphicsLogger.startLogging(QOpenGLDebugLogger::SynchronousLogging);
			}
			for (const QString& archivePath : archives)
			{
				QJsonObject result;
				result.insert("archive", archivePath);
				QString packError;
				bool isOpened = renderer.Open(archivePath, packError);
				result.insert("opened", isOpened);
				QJsonArray paths;
				bool hasPassed = isOpened;
				for (int pathIndex = 0; isOpened && pathIndex < 2; pathIndex++)
				{
					bool isFinalRender = pathIndex == 1;
					QString pathName = isFinalRender ? "final" : "preview";
					QJsonObject path;
					path.insert("path", pathName);
					QJsonArray frames;
					bool hasSavedOutput = true;
					IntType targetId = surface_create_ext2(outputSize.width(), outputSize.height(), true, false);
					global::render_quality = isFinalRender ? e_view_mode_RENDER : e_view_mode_SHADED;
					global::render_lights = true;
					global::render_particles = true;
					global::render_effects = true;
					global::render_hidden = isFinalRender;
					global::render_watermark = false;
					global::render_samples = -1;
					for (int frameIndex = 0; frameIndex < frameCount; frameIndex++)
					{
						graphicsMessages = QJsonArray();
						QJsonArray stages;
						bool hasFiniteStages = true;
						renderer.diagnosticObserver = [&stages, &hasFiniteStages](const QString& name, Surface* surface)
						{
							QJsonObject stage = MeasureOutput(*surface);
							stage.insert("program", name);
							hasFiniteStages = hasFiniteStages && stage.value("nonfinitePixels").toInt(-1) == 0;
							stages.append(stage);
						};
						render_start({ targetId, null_, outputSize.width(), outputSize.height() });
						if (isFinalRender)
						{
							render_high(scope);
						}
						else
						{
							render_low(scope);
						}
						render_done();
						GFX->SubmitBatch();
						renderer.diagnosticObserver = {};
						Surface* outputSurface = FindAssetReq(Surface, targetId);
						QJsonObject pixels = MeasureOutput(*outputSurface);
						QJsonObject frame;
						frame.insert("frame", frameIndex);
						frame.insert("pixels", pixels);
						frame.insert("stages", stages);
						frame.insert("capturedDraws", renderer.GetCapturedGeometryDrawCount());
						frame.insert("replayedDraws", renderer.GetRenderedGeometryDrawCount());
						frame.insert("error", renderer.GetLastRenderError());
						QJsonArray graphicsErrors = ReadGraphicsErrors();
						frame.insert("graphicsErrors", graphicsErrors);
						frame.insert("graphicsMessages", graphicsMessages);
						QString shadowPlacementError;
						bool hasStableShadowPlacement = renderer.CheckShadowCameraPlacement(shadowPlacementError);
						frame.insert("shadowCameraPlacementVerified", hasStableShadowPlacement);
						frame.insert("shadowCameraPlacementError", shadowPlacementError);
						QString receiverError;
						bool receiverChecked = false;
						float receiverDifference = 0.0f;
						float contactValue = 1.0f;
						bool hasStableReceiver = renderer.CheckShadowReceiverStability(receiverError, receiverChecked,
							receiverDifference, contactValue, false);
						frame.insert("shadowReceiverVerified", receiverChecked && hasStableReceiver);
						frame.insert("shadowReceiverMaximumDifference", receiverDifference);
						frame.insert("shadowReceiverContactValue", contactValue);
						frame.insert("shadowReceiverError", receiverError);
						bool hasGeometry = renderer.GetCapturedGeometryDrawCount() > 0;
						bool hasPackOutput = !stages.isEmpty() && renderer.GetLastRenderError().isEmpty();
						bool hasFinitePixels = pixels.value("nonfinitePixels").toInt(-1) == 0;
						bool hasVisibleImage = pixels.value("displayBlackPixelRatio").toDouble(1.0) < 0.99;
						hasPassed = hasPassed && hasGeometry && hasPackOutput && hasFiniteStages && hasFinitePixels &&
							graphicsErrors.isEmpty() && graphicsMessages.isEmpty() && hasSavedOutput && hasVisibleImage &&
							hasStableShadowPlacement && (!receiverChecked || hasStableReceiver);
						frames.append(frame);
						if (frameIndex == frameCount - 1)
						{
							QString outputName = QString::number(results.size()) + "-" + pathName + "-output.png";
							bool isSaved = outputSurface->ToImage().save(outputDirectory.filePath(outputName));
							hasSavedOutput = isSaved;
							path.insert("output", outputName);
							hasPassed = hasPassed && isSaved;
						}
						if (!hasPassed)
						{
							break;
						}
					}
					path.insert("frames", frames);
					paths.append(path);
					surface_free(targetId);
				}
				result.insert("paths", paths);
				result.insert("error", packError);
				result.insert("smokeCheckPassed", hasPassed);
				results.append(result);
				renderer.Close();
			}
		}
		catch (const QString& exception)
		{
			ShaderPackRenderer::Instance().diagnosticObserver = {};
			error = exception;
		}
		return results;
	}

	void InitializeShaderPackDiagnostics()
	{
		QOpenGLContext* context = new QOpenGLContext(App);
		context->setFormat(QSurfaceFormat::defaultFormat());
		if (!context->create())
		{
			throw QString("Could not create the shader-pack diagnostic OpenGL context.");
		}
		QOffscreenSurface* surface = new QOffscreenSurface(nullptr, App);
		surface->setFormat(context->format());
		surface->create();
		if (!surface->isValid() || !context->makeCurrent(surface))
		{
			throw QString("Could not activate the shader-pack diagnostic OpenGL surface.");
		}
		GFX->Init(context);
		GFX->glGenVertexArrays(1, &GFX->glCurrentVboId);
		GFX->shader = PR->GetShader();
		if (!GFX->shader || !GFX->shader->IsLoaded() || !GFX->shader->BeginUse())
		{
			throw QString("The primitive renderer could not initialize for shader-pack diagnostics.");
		}
	}

	int RunShaderPackDiagnostics(const QStringList& arguments, const QString& startupError)
	{
		int checkIndex = arguments.indexOf("--shaderpack-check");
		if (checkIndex < 0 || arguments.size() < checkIndex + 3)
		{
			return 2;
		}
		QString reportPath = arguments[checkIndex + 1];
		QStringList archivePaths = arguments.mid(checkIndex + 2);
		QSize fixtureSize(1280, 720);
		int frameCount = 3;
		QString viewMode = "scene";
		QString projectPath;
		QString runtimeDirectory = QCoreApplication::applicationDirPath();
		for (int argumentIndex = archivePaths.size() - 1; argumentIndex >= 0; argumentIndex--)
		{
			QString argument = archivePaths[argumentIndex];
			if (argument.startsWith("--runtime="))
			{
				runtimeDirectory = argument.mid(10);
				archivePaths.removeAt(argumentIndex);
				continue;
			}
			if (argument.startsWith("--project="))
			{
				projectPath = argument.mid(10);
				archivePaths.removeAt(argumentIndex);
				continue;
			}
			if (argument.startsWith("--view="))
			{
				viewMode = argument.mid(7);
				if (viewMode != "scene" && viewMode != "distant" && viewMode != "sky" && viewMode != "underwater")
				{
					return 2;
				}
				archivePaths.removeAt(argumentIndex);
				continue;
			}
			if (argument.startsWith("--frames="))
			{
				bool hasValidCount = false;
				frameCount = argument.mid(QString("--frames=").size()).toInt(&hasValidCount);
				if (!hasValidCount || frameCount < 1 || frameCount > 120)
				{
					return 2;
				}
				archivePaths.removeAt(argumentIndex);
				continue;
			}
			if (!argument.startsWith("--size="))
			{
				continue;
			}
			static const QRegularExpression sizeArgument("^--size=([0-9]+)x([0-9]+)$");
			QRegularExpressionMatch match = sizeArgument.match(argument);
			bool hasValidWidth = false;
			bool hasValidHeight = false;
			int width = match.captured(1).toInt(&hasValidWidth);
			int height = match.captured(2).toInt(&hasValidHeight);
			if (!match.hasMatch() || !hasValidWidth || !hasValidHeight || width < 32 || width > 8192 || height < 32 || height > 8192)
			{
				return 2;
			}
			fixtureSize = QSize(width, height);
			archivePaths.removeAt(argumentIndex);
		}
		if (archivePaths.isEmpty())
		{
			return 2;
		}
		QFileInfo reportFile(reportPath);
		QDir reportDirectory = reportFile.absoluteDir();
		if (!reportDirectory.exists() && !reportDirectory.mkpath("."))
		{
			return 2;
		}
		QJsonObject report;
		report.insert("generatedAtUtc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
		report.insert("scope", "Native fixture, real scene capture, and actual composite/final renderer");
		report.insert("compatibilityVerified", false);
		report.insert("width", fixtureSize.width());
		report.insert("height", fixtureSize.height());
		report.insert("framesPerPack", frameCount);
		report.insert("view", viewMode);
		report.insert("startupError", startupError);
		QJsonArray results;
		QFile::remove(reportDirectory.filePath("native-input.png"));
		QStringList previousImages = reportDirectory.entryList({"*-output.png"}, QDir::Files);
		QRegularExpression indexedOutput("^\\d+-output\\.png$");
		for (const QString& imageName : previousImages)
		{
			if (indexedOutput.match(imageName).hasMatch())
			{
				QFile::remove(reportDirectory.filePath(imageName));
			}
		}
		bool hasPassedAll = startupError.isEmpty();
		if (startupError.isEmpty() && !projectPath.isEmpty())
		{
			gmlGlobal::working_directory = QDir(runtimeDirectory).absolutePath() + "/";
			report.insert("scope", "Saved project through native preview and final render paths");
			report.insert("project", projectPath);
			QFile projectFile(projectPath);
			projectFile.open(QIODevice::ReadOnly);
			QByteArray originalHash = QCryptographicHash::hash(projectFile.readAll(), QCryptographicHash::Sha256);
			projectFile.close();
			QString projectError;
			results = CheckDiagnosticProject(projectPath, archivePaths, reportDirectory, fixtureSize, frameCount, report, projectError);
			report.insert("projectError", projectError);
			projectFile.open(QIODevice::ReadOnly);
			QByteArray finalHash = QCryptographicHash::hash(projectFile.readAll(), QCryptographicHash::Sha256);
			bool isProjectUnchanged = originalHash == finalHash;
			report.insert("projectUnchanged", isProjectUnchanged);
			hasPassedAll = hasPassedAll && projectError.isEmpty() && isProjectUnchanged && results.size() == archivePaths.size();
			for (const QJsonValue& result : results)
			{
				hasPassedAll = hasPassedAll && result.toObject().value("smokeCheckPassed").toBool();
			}
		}
		else if (startupError.isEmpty())
		{
			report.insert("renderer", QString::fromLatin1(reinterpret_cast<const char*>(GFX->glGetString(GL_RENDERER))));
			Surface nativeScene(fixtureSize, true, false);
			Surface output(fixtureSize, false, true);
			QImage groundImage(8, 8, QImage::Format_RGBA8888);
			QImage cutoutImage(8, 8, QImage::Format_RGBA8888);
			for (int row = 0; row < 8; row++)
			{
				for (int column = 0; column < 8; column++)
				{
					int checkerValue = (column / 2 + row / 2) % 2 == 0 ? 255 : 150;
					groundImage.setPixelColor(column, row, QColor(checkerValue, checkerValue, checkerValue));
					bool hasLeaf = column == 3 || column == 4 || (row >= 3 && row <= 5 && column >= 1 && column <= 6);
					cutoutImage.setPixelColor(column, row, QColor(255, 255, 255, hasLeaf ? 255 : 0));
				}
			}
			QOpenGLTexture groundTexture(groundImage, QOpenGLTexture::DontGenerateMipMaps);
			QOpenGLTexture cutoutTexture(cutoutImage, QOpenGLTexture::DontGenerateMipMaps);
			GFX->surface = &nativeScene;
			nativeScene.BeginUse();
			QString temporalError;
			bool hasValidTemporalBuffers = ShaderPackRenderer::CheckTemporalBuffers(temporalError);
			report.insert("temporalBuffersVerified", hasValidTemporalBuffers);
			report.insert("temporalBufferError", temporalError);
			hasPassedAll = hasPassedAll && hasValidTemporalBuffers;
			VecType cameraPosition(80.0, -112.0, 80.0);
			VecType cameraTarget(0.0, 0.0, 16.0);
			double farDistance = 4096.0;
			bool isUnderwaterView = viewMode == "underwater";
			if (viewMode == "distant")
			{
				cameraPosition *= 100.0;
				farDistance *= 100.0;
			}
			else if (viewMode == "sky")
			{
				// Reproduce a zoomed-out editor above the cloud layer, looking away from the clouds.
				cameraPosition *= 100.0;
				farDistance *= 100.0;
				cameraTarget = cameraPosition + VecType(0.0, 32.0, 128.0);
			}
			else if (isUnderwaterView)
			{
				cameraTarget.z = 72.0;
			}
			Matrix nativeView = Matrix::LookAt(cameraPosition, cameraTarget, VecType(0.0, 0.0, 1.0));
			double aspectRatio = static_cast<double>(fixtureSize.width()) / fixtureSize.height();
			Matrix nativeProjection = Matrix::Perspective(-60.0, -aspectRatio, 0.8, farDistance);
			VertexBuffer originalWaterCells;
			originalWaterCells.AddWaterCell({{0, 0, 0}, {8.0f, 16.0f, 16.0f, 8.0f}}, 0);
			originalWaterCells.Complete();
			QByteArray cellData;
			QDataStream cellWriter(&cellData, QIODevice::WriteOnly);
			originalWaterCells.WriteWaterCells(cellWriter);
			QDataStream cellReader(cellData);
			VertexBuffer fixtureWaterCells;
			bool hasValidWaterCells = fixtureWaterCells.ReadWaterCells(cellReader);
			hasValidWaterCells = hasValidWaterCells && fixtureWaterCells.ContainsWater(VecType(4.0, 8.0, 9.0));
			hasValidWaterCells = hasValidWaterCells && !fixtureWaterCells.ContainsWater(VecType(4.0, 8.0, 11.0));
			hasValidWaterCells = hasValidWaterCells && !fixtureWaterCells.ContainsWater(VecType(-1.0, 8.0, 0.0));
			report.insert("sceneryWaterCellsVerified", hasValidWaterCells);
			hasPassedAll = hasPassedAll && hasValidWaterCells;
			for (int packIndex = 0; packIndex < archivePaths.size(); packIndex++)
			{
				DEBUG("Shader-pack diagnostic: " + archivePaths[packIndex]);
				QString imageName = QString::number(packIndex) + "-output.png";
				QString outputPath = reportDirectory.filePath(imageName);
				QJsonObject result;
				result.insert("archive", archivePaths[packIndex]);
				QString error;
				ShaderPackRenderer& renderer = ShaderPackRenderer::Instance();
				bool isOpened = renderer.Open(archivePaths[packIndex], error);
				result.insert("disabledPrograms", QJsonArray::fromStringList(renderer.GetLastSkippedPrograms()));
				result.insert("loadedCustomTextures", QJsonArray::fromStringList(renderer.GetLoadedCustomTextures()));
				result.insert("unavailableCustomResources", QJsonArray::fromStringList(renderer.GetUnavailableCustomResources()));
				QJsonArray stages;
				QJsonArray frames;
				int diagnosticFrameIndex = 0;
				bool hasFiniteFrames = true;
				bool hasFiniteStages = true;
				bool hasValidComputedSky = true;
				bool wasComputedSkyChecked = false;
				bool hasExecutedAllComputes = true;
				// Inspect each actual renderer output without changing the program chain or pixels.
				renderer.diagnosticObserver = [&](const QString& name, Surface* surface)
				{
					QJsonObject stage = MeasureOutput(*surface);
					hasFiniteStages = hasFiniteStages && stage.value("nonfinitePixels").toInt(-1) == 0;
					stage.insert("output", name);
					stage.insert("width", surface->size.width());
					stage.insert("height", surface->size.height());
					stage.insert("frame", diagnosticFrameIndex);
					if (name == "shaderpack_deferred4_a/4")
					{
						QJsonObject computedSky = MeasureComputedSkylight(*surface);
						wasComputedSkyChecked = true;
						hasValidComputedSky = hasValidComputedSky && computedSky.value("valid").toBool();
						stage.insert("computedSkylight", computedSky);
					}
					stages.append(stage);
				};
				result.insert("opened", isOpened);
				result.insert("nativeCloudsEnabled", renderer.HasNativeClouds());
				result.insert("editorOptionOverrides", QJsonArray::fromStringList(renderer.GetEditorOptionOverrides()));
				result.insert("generatedNoiseResolution", renderer.GetGeneratedNoiseResolution());
				result.insert("finiteProjectionGuardApplied", renderer.HasFiniteProjectionGuard());
				QStringList computePrograms = renderer.GetComputePrograms();
				result.insert("computePrograms", QJsonArray::fromStringList(computePrograms));
				bool isApplied = false;
				bool isCaptured = false;
				bool isOutputSaved = false;
				bool hasValidCoordinates = false;
				bool hasValidColorFiltering = false;
				if (isOpened)
				{
					for (diagnosticFrameIndex = 0; diagnosticFrameIndex < frameCount; diagnosticFrameIndex++)
					{
						isApplied = false;
						isCaptured = false;
						GFX->surface = &nativeScene;
						nativeScene.BeginUse();
						GFX->shader = PR->GetShader();
						GFX->shader->BeginUse();
						matrix_set(matrix_view, nativeView);
						matrix_set(matrix_projection, nativeProjection);
						renderer.BeginScene(output.id, false);
						ShaderPackEnvironment environment;
						environment.animationSeconds = static_cast<double>(diagnosticFrameIndex) / 20.0;
						renderer.SetEnvironment(environment);
						renderer.BeginGeometryCapture();
						// Use a transformed scenery cell and the actual camera to verify the pack's water uniform.
						Matrix previousModel = GFX->matrixM;
						double waterBottom = isUnderwaterView ? cameraPosition.z - 8.0 : cameraPosition.z - 16.0;
						Matrix waterModel = Matrix::Translation(cameraPosition.x - 8.0, cameraPosition.y - 8.0, waterBottom);
						matrix_set(matrix_world, waterModel);
						renderer.CheckSceneryWater(fixtureWaterCells.id, cameraPosition);
						matrix_set(matrix_world, previousModel);
						if (DrawDiagnosticScene(error, groundTexture.textureId(), cutoutTexture.textureId(), viewMode != "sky", isUnderwaterView))
						{
							Mesh<Vertex>::CleanBuffers();
							isCaptured = renderer.CaptureScene(0.8, farDistance, cameraPosition, Matrix::Identity());
							QString inputPath = reportDirectory.filePath("native-input.png");
							if (!report.contains("inputImage"))
							{
								if (nativeScene.ToImage().save(inputPath))
								{
									report.insert("inputImage", inputPath);
								}
								else
								{
									error = "Could not save the native input image.";
								}
							}
							GFX->surface = &output;
							output.BeginUse();
							if (diagnosticFrameIndex == 0)
							{
								hasValidCoordinates = CheckFullscreenCoordinates(renderer, nativeScene, output, isUnderwaterView, error);
								if (hasValidCoordinates)
								{
									hasValidColorFiltering = CheckColorFiltering(renderer, output, error);
								}
							}
							GFX->ClearColor(QColor(0, 0, 0, 0));
							if (hasValidCoordinates && hasValidColorFiltering)
							{
								isApplied = renderer.ApplyToCurrentSurface(&nativeScene);
							}
							if (!isApplied && !renderer.GetLastRenderError().isEmpty())
							{
								error = renderer.GetLastRenderError();
							}
							if (isApplied)
							{
								QJsonObject measurements = MeasureOutput(output);
								result.insert("pixels", measurements);
								if (measurements.value("nonfinitePixels").toInt() == 0 && diagnosticFrameIndex == frameCount - 1)
								{
									isOutputSaved = output.ToImage().save(outputPath);
									if (isOutputSaved)
									{
										result.insert("image", outputPath);
									}
									else
									{
										error = "Could not save the shader-pack output image.";
									}
								}
							}
						}
						QJsonObject frame;
						frame.insert("frame", diagnosticFrameIndex);
						frame.insert("captured", isCaptured);
						frame.insert("applied", isApplied);
						frame.insert("geometryDrawsCaptured", static_cast<int>(renderer.GetCapturedGeometryDrawCount()));
						frame.insert("geometryDrawsRendered", static_cast<int>(renderer.GetRenderedGeometryDrawCount()));
						int computeDispatches = static_cast<int>(renderer.GetComputeDispatchCount());
						frame.insert("computeDispatches", computeDispatches);
						hasExecutedAllComputes = hasExecutedAllComputes && computeDispatches == computePrograms.size();
						if (isApplied)
						{
							QJsonObject pixels = result.value("pixels").toObject();
							frame.insert("pixels", pixels);
							hasFiniteFrames = hasFiniteFrames && pixels.value("nonfinitePixels").toInt(-1) == 0;
						}
						else
						{
							result.remove("pixels");
						}
						frame.insert("error", error);
						frames.append(frame);
						if (!isApplied || !isCaptured || !error.isEmpty())
						{
							break;
						}
					}
				}
				result.insert("captured", isCaptured);
				result.insert("stages", stages);
				result.insert("allIntermediateOutputsFinite", hasFiniteStages);
				result.insert("allLoadedComputeProgramsExecuted", hasExecutedAllComputes);
				result.insert("computedSkylightVerified", wasComputedSkyChecked && hasValidComputedSky);
				result.insert("frames", frames);
				result.insert("applied", isApplied);
				result.insert("fullscreenCoordinatesVerified", hasValidCoordinates);
				result.insert("underwaterUniformVerified", isUnderwaterView && hasValidCoordinates);
				result.insert("colorBufferFilteringVerified", hasValidColorFiltering);
				result.insert("evaluatedCustomUniforms", QJsonArray::fromStringList(renderer.GetEvaluatedCustomUniforms()));
				result.insert("unavailableCustomUniforms", QJsonArray::fromStringList(renderer.GetUnavailableCustomUniforms()));
				int shadowGeometryPixels = 0;
				QString shadowError;
				bool hasValidShadows = !isApplied || renderer.CheckShadowBuffers(shadowError, shadowGeometryPixels);
				result.insert("shadowDepthVerified", isApplied && hasValidShadows && shadowGeometryPixels > 0);
				result.insert("shadowGeometryPixels", shadowGeometryPixels);
				result.insert("shadowError", shadowError);
				int waterPixels = 0;
				QString waterError;
				bool hasValidWater = !isApplied || renderer.CheckWaterBuffers(waterError, waterPixels, viewMode == "scene");
				result.insert("waterDepthVerified", isApplied && hasValidWater && waterPixels > 0);
				result.insert("waterPixels", waterPixels);
				result.insert("waterError", waterError);
				QString shadowPlacementError;
				bool hasStableShadowCamera = !isApplied || renderer.CheckShadowCameraPlacement(shadowPlacementError);
				result.insert("shadowCameraPlacementVerified", isApplied && hasStableShadowCamera && renderer.GetCapturedGeometryDrawCount() > 0);
				result.insert("shadowCameraPlacementError", shadowPlacementError);
				QString receiverError;
				bool wasReceiverChecked = false;
				float maximumReceiverDifference = 0.0f;
				float contactShadow = 1.0f;
				bool hasStableReceiver = !isApplied || renderer.CheckShadowReceiverStability(receiverError, wasReceiverChecked,
					maximumReceiverDifference, contactShadow, !isUnderwaterView);
				result.insert("shadowReceiverVerified", wasReceiverChecked && hasStableReceiver);
				result.insert("shadowReceiverError", receiverError);
				result.insert("shadowReceiverMaximumDifference", maximumReceiverDifference);
				result.insert("shadowReceiverContactValue", contactShadow);
				QString skyDepthError;
				bool hasValidSkyDepth = viewMode != "sky" || (isApplied && renderer.CheckEmptySkyDepth(skyDepthError));
				result.insert("emptySkyDepthVerified", viewMode == "sky" && hasValidSkyDepth);
				result.insert("skyDepthError", skyDepthError);
				QJsonArray graphicsErrors = ReadGraphicsErrors();
				result.insert("graphicsErrors", graphicsErrors);
				QJsonObject pixels = result.value("pixels").toObject();
				bool hasFiniteImage = pixels.contains("nonfinitePixels") && pixels.value("nonfinitePixels").toInt() == 0;
				bool hasVisibleImage = pixels.value("displayBlackPixelRatio").toDouble(1.0) < 0.99;
				if (isApplied && error.isEmpty() && !hasStableReceiver)
				{
					error = receiverError;
				}
				if (isApplied && error.isEmpty() && (!hasExecutedAllComputes || !hasValidComputedSky))
				{
					error = "A required compute pass did not execute or did not produce valid daylight sky irradiance.";
				}
				if (isApplied && error.isEmpty() && !hasVisibleImage)
				{
					error = "The final output is black after conversion to an 8-bit image.";
				}
				if (isApplied && error.isEmpty() && !hasFiniteStages)
				{
					error = "A required intermediate program produced nonfinite pixels.";
				}
				result.insert("error", error);
				bool hasPassed = hasValidTemporalBuffers && hasValidShadows && hasValidWater && hasStableShadowCamera && hasStableReceiver && hasValidSkyDepth &&
					hasExecutedAllComputes && hasValidComputedSky && isOpened && isCaptured && isApplied && isOutputSaved &&
					hasFiniteImage && hasFiniteFrames && hasFiniteStages && frames.size() == frameCount && hasVisibleImage && graphicsErrors.isEmpty() && error.isEmpty();
				result.insert("smokeCheckPassed", hasPassed);
				hasPassedAll = hasPassedAll && hasPassed;
				results.append(result);
				renderer.Close();
			}
			GFX->surface = nullptr;
			GFX->shader->EndUse();
		}
		report.insert("packs", results);
		report.insert("allSmokeChecksPassed", hasPassedAll);
		QSaveFile reportOutput(reportPath);
		if (!reportOutput.open(QIODevice::WriteOnly))
		{
			return 2;
		}
		QByteArray json = QJsonDocument(report).toJson(QJsonDocument::Indented);
		if (reportOutput.write(json) != json.size() || !reportOutput.commit())
		{
			return 2;
		}
		return hasPassedAll ? 0 : 1;
	}
}

#endif
