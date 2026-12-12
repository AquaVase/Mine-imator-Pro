#pragma once

#include "ConnectedTextureRules.hpp"
#include "Asset.hpp"
#include <QImage>
#include <QHash>
#include <memory>
#include <vector>

namespace CppProject
{
	struct Sprite;
	struct VertexBuffer;

	// Keeps a resource pack's rule document and decoded tile channels alive independently of extracted files.
	struct ConnectedTexturePack
	{
		ConnectedTextureRules declarations;
		QHash<QString, std::array<QImage, 3>> images;
		QString textureDirectory;
		// Loads all declared tile channels before the resource loader removes its temporary extraction directory.
		static std::shared_ptr<const ConnectedTexturePack> Load(const QString& directory);
	};

	// Owns a derived draw layout for a scenery buffer and one selected diffuse/material/normal resource triple.
	struct ConnectedTextureDrawCache
	{
		struct Group
		{
			std::unique_ptr<VertexBuffer> buffer;
			std::array<std::unique_ptr<Sprite>, 3> tiles;
			bool hasReplacement = false;
			bool overlay = false;
		};
		// Releases the derived native assets; defined where Sprite and VertexBuffer are complete types.
		~ConnectedTextureDrawCache();
		// Checks both atlas IDs and pack-document ownership so reloading a resource cannot retain stale rules.
		bool Matches(const std::array<IntType, 3>& selectedAtlases) const;
		// Builds groups with tile-local UVs, retaining untouched triangles in an atlas-backed group.
		bool Build(const VertexBuffer& source, const std::array<IntType, 3>& selectedAtlases);
		// Submits each group through the normal native renderer and restores the caller's atlas textures.
		void Render() const;
		std::array<IntType, 3> atlases = {-1, -1, -1};
		std::array<std::shared_ptr<const ConnectedTexturePack>, 3> packs;
		std::vector<Group> groups;
	};
}
