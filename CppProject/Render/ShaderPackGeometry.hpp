#pragma once

#include <QMatrix4x4>
#include <QOpenGLBuffer>
#include <QVector4D>

namespace CppProject
{
	// Retains one native material image and its own atlas region, independent of the albedo atlas layout.
	struct ShaderPackMaterialTexture
	{
		unsigned int texture = 0;
		QVector4D uvRect = QVector4D(0.0f, 0.0f, 1.0f, 1.0f);
		bool hasFiltering = false;
	};

	// Retains native immutable mesh buffer references and draw inputs until its scene capture is replaced.
	struct ShaderPackGeometryDraw
	{
		QOpenGLBuffer vertices;
		QOpenGLBuffer indices;
		QMatrix4x4 model;
		QVector4D tint = QVector4D(1.0f, 1.0f, 1.0f, 1.0f);
		QVector4D uvRect = QVector4D(0.0f, 0.0f, 1.0f, 1.0f);
		unsigned int albedoTexture = 0;
		ShaderPackMaterialTexture normalMap;
		ShaderPackMaterialTexture specularMap;
		int indexCount = 0;
		bool hasCulling = false;
		bool cullsFront = false;
		bool hasRepeatingAlbedo = true;
		bool hasFilteredAlbedo = false;
		bool hasAlbedoMipmaps = false;
		QVector4D windMotion;
		QVector4D windDirection;
		float windEnable = 0.0f;
		bool isWater = false;
		QVector3D boundsMinimum;
		QVector3D boundsMaximum;
		bool hasBounds = false;
	};
}
