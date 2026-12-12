#include "ShaderPackTexture.hpp"

#include "ShaderPack.hpp"

#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLFunctions_3_3_Core>
#include <QRegularExpression>
#include <limits>

namespace CppProject
{
	ShaderPackTexture::~ShaderPackTexture()
	{
		Clear();
	}

	void ShaderPackTexture::Clear()
	{
		if (textureId && ownsTexture)
		{
			QOpenGLContext* context = QOpenGLContext::currentContext();
			if (context)
			{
				context->functions()->glDeleteTextures(1, &textureId);
			}
		}
		textureId = 0;
		ownsTexture = true;
	}

	GLenum ShaderPackTexture::SamplerTarget(const QString& samplerType)
	{
		if (samplerType.endsWith("2DRect"))
		{
			return GL_TEXTURE_RECTANGLE;
		}
		if (samplerType.endsWith("1D"))
		{
			return GL_TEXTURE_1D;
		}
		if (samplerType.endsWith("3D"))
		{
			return GL_TEXTURE_3D;
		}
		if (samplerType.endsWith("2D") || samplerType.endsWith("2DShadow"))
		{
			return GL_TEXTURE_2D;
		}
		return 0;
	}

	bool ShaderPackTexture::MatchesSampler(const QString& samplerType) const
	{
		QString suffix;
		switch (target)
		{
			case GL_TEXTURE_1D: suffix = "1D"; break;
			case GL_TEXTURE_2D: suffix = "2D"; break;
			case GL_TEXTURE_3D: suffix = "3D"; break;
			case GL_TEXTURE_RECTANGLE: suffix = "2DRect"; break;
			default: return false;
		}
		QString prefix = "sampler";
		if (format.isInteger)
		{
			prefix = format.isUnsigned ? "usampler" : "isampler";
		}
		return samplerType == prefix + suffix;
	}

	bool ShaderPackTexture::Load(const ShaderPackSource& source, const QString& specification, QString& error)
	{
		Clear();
		target = GL_TEXTURE_2D;
		format = ShaderPackGL::ColorFormat();
		hasLinearFilter = true;
		hasClamp = true;
		width = 0;
		height = 1;
		depth = 1;
		QStringList tokens = specification.trimmed().split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
		if (tokens.isEmpty() || tokens.first().contains(':'))
		{
			error = "Custom texture must name a file inside the shader archive: " + specification;
			return false;
		}
		QString path = tokens.first();
		if (path.startsWith('/'))
		{
			path.remove(0, 1);
		}
		QByteArray pixels;
		if (!source.ReadSource(path, pixels, error))
		{
			return false;
		}
		GLenum uploadFormat = GL_RGBA;
		GLenum uploadType = GL_UNSIGNED_BYTE;
		if (tokens.size() == 1)
		{
			QImage image = QImage::fromData(pixels);
			if (image.isNull())
			{
				error = "Could not decode shader-pack image: " + path;
				return false;
			}
			// Match Minecraft image row order; shader packs sample these images without a vertical flip.
			QImage rgba = image.convertToFormat(QImage::Format_RGBA8888);
			width = rgba.width();
			height = rgba.height();
			pixels = QByteArray(reinterpret_cast<const char*>(rgba.constBits()), rgba.sizeInBytes());
			ShaderPackGL::FindColorFormat("RGBA8", format);
			// SimpleShaderTexture defaults differ from raw texture defaults.
			hasLinearFilter = false;
			hasClamp = false;
		}
		else
		{
			static const QMap<QString, GLenum> targets = {{"TEXTURE_1D", GL_TEXTURE_1D}, {"TEXTURE_2D", GL_TEXTURE_2D},
				{"TEXTURE_3D", GL_TEXTURE_3D}, {"TEXTURE_RECTANGLE", GL_TEXTURE_RECTANGLE}};
			if (tokens.size() < 6 || !targets.contains(tokens[1]) || !ShaderPackGL::FindColorFormat(tokens[2], format))
			{
				error = "Invalid raw texture declaration: " + specification;
				return false;
			}
			target = targets.value(tokens[1]);
			int dimensionCount = target == GL_TEXTURE_1D ? 1 : (target == GL_TEXTURE_3D ? 3 : 2);
			if (tokens.size() != dimensionCount + 5)
			{
				error = "Invalid raw texture argument count: " + specification;
				return false;
			}
			int* dimensions[] = {&width, &height, &depth};
			for (int dimensionIndex = 0; dimensionIndex < dimensionCount; dimensionIndex++)
			{
				bool hasValidDimension = false;
				*dimensions[dimensionIndex] = tokens[3 + dimensionIndex].toInt(&hasValidDimension);
				if (!hasValidDimension || *dimensions[dimensionIndex] <= 0)
				{
					error = "Invalid raw texture dimensions: " + specification;
					return false;
				}
			}
			struct PixelLayout
			{
				GLenum value;
				int componentCount;
			};
			static const QMap<QString, PixelLayout> layouts = {
				{"RED", {GL_RED, 1}}, {"RG", {GL_RG, 2}}, {"RGB", {GL_RGB, 3}}, {"RGBA", {GL_RGBA, 4}},
				{"BGR", {GL_BGR, 3}}, {"BGRA", {GL_BGRA, 4}}, {"RED_INTEGER", {GL_RED_INTEGER, 1}},
				{"RG_INTEGER", {GL_RG_INTEGER, 2}}, {"RGB_INTEGER", {GL_RGB_INTEGER, 3}}, {"RGBA_INTEGER", {GL_RGBA_INTEGER, 4}}
			};
			static const QMap<QString, PixelLayout> types = {
				{"BYTE", {GL_BYTE, 1}}, {"UNSIGNED_BYTE", {GL_UNSIGNED_BYTE, 1}},
				{"SHORT", {GL_SHORT, 2}}, {"UNSIGNED_SHORT", {GL_UNSIGNED_SHORT, 2}},
				{"INT", {GL_INT, 4}}, {"UNSIGNED_INT", {GL_UNSIGNED_INT, 4}},
				{"HALF_FLOAT", {GL_HALF_FLOAT, 2}}, {"FLOAT", {GL_FLOAT, 4}}
			};
			QString layoutName = tokens[3 + dimensionCount];
			QString typeName = tokens[4 + dimensionCount];
			if (!layouts.contains(layoutName) || !types.contains(typeName))
			{
				error = "Unsupported raw texture pixel layout/type: " + specification;
				return false;
			}
			PixelLayout layout = layouts.value(layoutName);
			PixelLayout type = types.value(typeName);
			uploadFormat = layout.value;
			uploadType = type.value;
			qint64 rowBytes = static_cast<qint64>(width) * layout.componentCount * type.componentCount;
			// Bound the product before multiplying height/depth, and reject truncated/extra payload data.
			qint64 maximumBytes = pixels.size();
			if (rowBytes > maximumBytes || height > maximumBytes / rowBytes)
			{
				error = "Raw texture byte count does not match its dimensions: " + path;
				return false;
			}
			qint64 sliceBytes = rowBytes * height;
			if (depth > maximumBytes / sliceBytes || sliceBytes * depth != maximumBytes)
			{
				error = "Raw texture byte count does not match its dimensions: " + path;
				return false;
			}
			bool hasIntegerUpload = layoutName.endsWith("_INTEGER");
			if (hasIntegerUpload != format.isInteger)
			{
				error = "Raw texture numeric class does not match its internal format: " + path;
				return false;
			}
		}
		if (source.ContainsSource(path + ".mcmeta"))
		{
			QByteArray metadata;
			if (!source.ReadSource(path + ".mcmeta", metadata, error))
			{
				return false;
			}
			QJsonParseError parseError;
			QJsonDocument document = QJsonDocument::fromJson(metadata, &parseError);
			if (parseError.error != QJsonParseError::NoError || !document.isObject())
			{
				error = "Invalid custom texture metadata: " + path;
				return false;
			}
			QJsonObject textureMetadata = document.object().value("texture").toObject();
			hasLinearFilter = textureMetadata.value("blur").toBool(hasLinearFilter);
			hasClamp = textureMetadata.value("clamp").toBool(hasClamp);
		}
		if (format.isInteger)
		{
			hasLinearFilter = false;
		}
		return UploadPixels(pixels, uploadFormat, uploadType, path, error);
	}

	bool ShaderPackTexture::GenerateNoise(int resolution, QString& error)
	{
		Clear();
		QOpenGLContext* context = QOpenGLContext::currentContext();
		if (!context)
		{
			error = "Generated noise requires a current OpenGL context.";
			return false;
		}
		GLint maximumSize = 0;
		context->functions()->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximumSize);
		if (resolution < 1 || resolution > maximumSize)
		{
			error = "Invalid generated noise resolution: " + QString::number(resolution);
			return false;
		}
		qint64 byteCount = static_cast<qint64>(resolution) * resolution * 3;
		if (byteCount > std::numeric_limits<int>::max())
		{
			error = "The generated noise image exceeds the byte-array size limit.";
			return false;
		}
		QByteArray pixels(static_cast<int>(byteCount), '\0');
		// Uses unsigned overflow and an explicit arithmetic right shift to reproduce Java int xorshift semantics.
		auto scramble = [](quint32 seed)
		{
			seed ^= seed << 13;
			quint32 shifted = seed >> 17;
			if ((seed & 0x80000000u) != 0u)
			{
				shifted |= 0xffff8000u;
			}
			seed ^= shifted;
			return seed ^ (seed << 5);
		};
		int offset = 0;
		for (int row = 0; row < resolution; row++)
		{
			for (int column = 0; column < resolution; column++)
			{
				for (quint32 channel = 1; channel <= 3; channel++)
				{
					quint32 coordinates = scramble(static_cast<quint32>(column)) + scramble(static_cast<quint32>(row) * 19u);
					quint32 seed = coordinates * scramble(channel * 23u) - channel;
					quint32 noise = scramble(seed);
					// Java signed remainder may be negative; casting its byte result preserves these unsigned pixel bits.
					int remainder = static_cast<int>(noise & 127u);
					if ((noise & 0x80000000u) != 0u && remainder != 0)
					{
						remainder -= 128;
					}
					int byteValue = remainder < 0 ? remainder + 256 : remainder;
					pixels[offset] = static_cast<char>(static_cast<uchar>(byteValue));
					offset++;
				}
			}
		}
		target = GL_TEXTURE_2D;
		ShaderPackGL::FindColorFormat("RGB8", format);
		width = resolution;
		height = resolution;
		depth = 1;
		hasLinearFilter = true;
		hasClamp = false;
		return UploadPixels(pixels, GL_RGB, GL_UNSIGNED_BYTE, "OptiFine generated noise", error);
	}

	bool ShaderPackTexture::UploadPixels(const QByteArray& pixels, GLenum uploadFormat, GLenum uploadType,
		const QString& sourceName, QString& error)
	{
		QOpenGLContext* context = QOpenGLContext::currentContext();
		QOpenGLFunctions_3_3_Core* functions = context ? context->versionFunctions<QOpenGLFunctions_3_3_Core>() : nullptr;
		if (!functions || !functions->initializeOpenGLFunctions())
		{
			error = "Custom textures require a current OpenGL 3.3 context.";
			return false;
		}
		GLenum bindingName = GL_TEXTURE_BINDING_2D;
		GLenum sizeLimitName = GL_MAX_TEXTURE_SIZE;
		if (target == GL_TEXTURE_1D)
		{
			bindingName = GL_TEXTURE_BINDING_1D;
		}
		else if (target == GL_TEXTURE_3D)
		{
			bindingName = GL_TEXTURE_BINDING_3D;
			sizeLimitName = GL_MAX_3D_TEXTURE_SIZE;
		}
		else if (target == GL_TEXTURE_RECTANGLE)
		{
			bindingName = GL_TEXTURE_BINDING_RECTANGLE;
			sizeLimitName = GL_MAX_RECTANGLE_TEXTURE_SIZE;
		}
		GLint sizeLimit = 0;
		functions->glGetIntegerv(sizeLimitName, &sizeLimit);
		if (width > sizeLimit || height > sizeLimit || depth > sizeLimit)
		{
			error = "Custom texture dimensions exceed the GPU limit: " + sourceName;
			return false;
		}
		GLint previousBinding = 0;
		GLint previousUnpackBuffer = 0;
		GLint previousUnpack[8] = {};
		const GLenum unpackNames[] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_IMAGE_HEIGHT,
			GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_IMAGES, GL_UNPACK_SWAP_BYTES, GL_UNPACK_LSB_FIRST};
		functions->glGetIntegerv(bindingName, &previousBinding);
		functions->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previousUnpackBuffer);
		functions->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		for (int unpackIndex = 0; unpackIndex < 8; unpackIndex++)
		{
			functions->glGetIntegerv(unpackNames[unpackIndex], &previousUnpack[unpackIndex]);
			functions->glPixelStorei(unpackNames[unpackIndex], unpackIndex == 0 ? 1 : 0);
		}
		functions->glGenTextures(1, &textureId);
		functions->glBindTexture(target, textureId);
		if (target == GL_TEXTURE_1D)
		{
			functions->glTexImage1D(target, 0, format.internalFormat, width, 0, uploadFormat, uploadType, pixels.constData());
		}
		else if (target == GL_TEXTURE_3D)
		{
			functions->glTexImage3D(target, 0, format.internalFormat, width, height, depth, 0, uploadFormat, uploadType, pixels.constData());
		}
		else
		{
			functions->glTexImage2D(target, 0, format.internalFormat, width, height, 0, uploadFormat, uploadType, pixels.constData());
		}
		GLint filter = hasLinearFilter ? GL_LINEAR : GL_NEAREST;
		GLint wrap = hasClamp || target == GL_TEXTURE_RECTANGLE ? GL_CLAMP_TO_EDGE : GL_REPEAT;
		functions->glTexParameteri(target, GL_TEXTURE_MIN_FILTER, filter);
		functions->glTexParameteri(target, GL_TEXTURE_MAG_FILTER, filter);
		functions->glTexParameteri(target, GL_TEXTURE_WRAP_S, wrap);
		if (target != GL_TEXTURE_1D)
		{
			functions->glTexParameteri(target, GL_TEXTURE_WRAP_T, wrap);
		}
		if (target == GL_TEXTURE_3D)
		{
			functions->glTexParameteri(target, GL_TEXTURE_WRAP_R, wrap);
		}
		GLenum uploadError = functions->glGetError();
		functions->glBindTexture(target, previousBinding);
		functions->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, previousUnpackBuffer);
		for (int unpackIndex = 0; unpackIndex < 8; unpackIndex++)
		{
			functions->glPixelStorei(unpackNames[unpackIndex], previousUnpack[unpackIndex]);
		}
		if (uploadError != GL_NO_ERROR)
		{
			error = "Custom texture upload failed for " + sourceName + ": OpenGL enum " + QString::number(uploadError);
			Clear();
			return false;
		}
		return true;
	}
}
