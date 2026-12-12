#pragma once

#include "ShaderPackGL.hpp"

namespace CppProject
{
	struct ShaderPackSource;

	// Owns one archive-backed custom texture; created and destroyed with a current GL context.
	struct ShaderPackTexture
	{
		// Creates an empty texture owner without allocating GPU storage.
		ShaderPackTexture() = default;
		// Releases the owned GPU texture; the creation context must be current.
		~ShaderPackTexture();
		ShaderPackTexture(const ShaderPackTexture&) = delete;
		ShaderPackTexture& operator=(const ShaderPackTexture&) = delete;

		// Loads an image or a typed raw 1D/2D/3D/rectangle declaration from an open archive.
		bool Load(const ShaderPackSource& source, const QString& specification, QString& error);
		// Generates OptiFine's deterministic RGB high-frequency noise with linear filtering and repeat wrapping.
		bool GenerateNoise(int resolution, QString& error);
		// Deletes GPU storage; requires the creation context to be current.
		void Clear();
		// Returns whether the texture target and numeric class match a reflected sampler type.
		bool MatchesSampler(const QString& samplerType) const;
		// Returns the GL target associated with a reflected sampler type, or zero if unsupported.
		static GLenum SamplerTarget(const QString& samplerType);

		GLuint textureId = 0;
		GLenum target = GL_TEXTURE_2D;
		ShaderPackGL::ColorFormat format;
		bool hasLinearFilter = true;
		bool hasClamp = true;
		int width = 0;
		int height = 1;
		int depth = 1;
		// Native Mine-imator atlas aliases are borrowed and must not be deleted with this object.
		bool ownsTexture = true;
	private:
		// Uploads validated image/noise bytes to the declared target and restores caller GL unpack/binding state.
		bool UploadPixels(const QByteArray& pixels, GLenum uploadFormat, GLenum uploadType, const QString& sourceName, QString& error);
	};
}
