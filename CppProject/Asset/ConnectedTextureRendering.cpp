#include "ConnectedTextureRendering.hpp"
#include "Generated/Scripts.hpp"
#include "Sprite.hpp"
#include "VertexBuffer.hpp"
#include <QDir>
#include <QFileInfo>
#include <QSet>

namespace CppProject
{
	namespace
	{
		struct TileSelection
		{
			QString path;
			std::array<QString, 4> compactPaths;
			bool matched = false;
			bool compact = false;
			bool overlay = false;
		};
		// Returns a canonical block texture key from the fixed native atlas slot, stripping alpha variants.
		QString TextureName(quint16 slot)
		{
			const auto* assets = ObjType(obj_minecraft_assets, global::mc_assets);
			const List& textures = DsList(assets->block_texture_list);
			if (slot >= textures.vec.size())
			{
				return {};
			}
			QString name = textures.Value(slot).ToStr().QStr();
			name.remove(" opaque");
			name.remove(" noalpha");
			return name;
		}

		// Chooses the first matching rule for this channel; an empty path retains the already populated base atlas.
		TileSelection SelectTile(const ConnectedTexturePack& pack, const ConnectedTextureFace& face, const QString& name)
		{
			QString originalTile;
			if (!pack.textureDirectory.isEmpty())
			{
				originalTile = pack.textureDirectory + "/" + name;
			}
			for (const auto& rule : pack.declarations.Rules())
			{
				if (!ConnectedTextureRules::Matches(rule, name, face.blockState))
				{
					continue;
				}
				// Neighbor matching was captured from original block models, before any resource-pack selection.
				auto isConnected = [&](const ConnectedTextureRules::Position& offset)
				{
					return face.IsConnected(rule.connect, offset);
				};
				int index = ConnectedTextureRules::Select(rule, ConnectedTextureRules::Face(face.face),
					face.position, isConnected, ConnectedTextureRules::Axis(face.axis), originalTile, face.linkedHeight);
				if (index < 0)
				{
					continue;
				}
				TileSelection selection;
				selection.matched = true;
				selection.overlay = rule.method == ConnectedTextureRules::Method::OverlayFixed ||
					rule.method == ConnectedTextureRules::Method::OverlayRandom ||
					rule.method == ConnectedTextureRules::Method::OverlayRepeat;
				if (rule.method == ConnectedTextureRules::Method::CtmCompact)
				{
					selection.compact = true;
					for (int quadrant = 0; quadrant < 4; quadrant++)
					{
						int tileIndex = ConnectedTextureRules::CompactTileIndex(rule, index, quadrant);
						if (tileIndex < 0 || tileIndex >= rule.tiles.size())
						{
							return {};
						}
						selection.compactPaths[quadrant] = rule.tiles[tileIndex];
					}
					if (selection.compactPaths[0].startsWith('<'))
					{
						return selection;
					}
					if (pack.images.value(selection.compactPaths[0])[0].isNull())
					{
						continue;
					}
					return selection;
				}
				if (rule.tiles[index] == "<skip>" || rule.tiles[index] == "<default>")
				{
					// OptiFine's special markers keep the source icon and terminate this rule's precedence.
					return selection;
				}
				if (pack.images.value(rule.tiles[index])[0].isNull())
				{
					continue;
				}
				// The production resource loader has already put all-face fixed replacements into the original atlas.
				if (ConnectedTextureRules::IsAtlasReplacement(rule))
				{
					return selection;
				}
				selection.path = rule.tiles[index];
				return selection;
			}
			return {};
		}

		// Supplies a flat normal or nonmetallic material when a replacement tile lacks its companion channel.
		QImage DefaultChannel(int channel)
		{
			QImage image(1, 1, QImage::Format_RGBA8888);
			QColor color = channel == 2 ? QColor(128, 128, 255, 255) : QColor(0, 0, 0, 255);
			image.fill(color);
			return image;
		}

		// Crops a source tile only when another channel needs local UVs; ordinary atlases remain unmodified.
		QImage BaseTile(const Sprite& atlas, quint16 slot, int channel)
		{
			QImage image = atlas.GetImage(0);
			if (image.isNull())
			{
				return DefaultChannel(channel);
			}
			if (image.width() < 32 || image.height() < 32)
			{
				return image;
			}
			int tileWidth = image.width() / 32;
			int tileHeight = image.height() / 32;
			return image.copy((slot % 32) * tileWidth, (slot / 32) * tileHeight, tileWidth, tileHeight);
		}

		// Maps one vertex from the original atlas cell into the standalone replacement tile's coordinates.
		Vertex LocalVertex(Vertex vertex, quint16 slot)
		{
			vertex.u = vertex.u * 32 - slot % 32;
			vertex.v = vertex.v * 32 - slot / 32;
			return vertex;
		}

		// Bilinearly interpolates one compact sub-quad while preserving packed face attributes.
		Vertex InterpolateVertex(const std::array<Vertex, 4>& corners, float horizontal, float vertical)
		{
			float topWeight = 1.0f - vertical;
			float bottomWeight = vertical;
			float leftWeight = 1.0f - horizontal;
			float rightWeight = horizontal;
			Vertex result = corners[0];
			result.x = corners[0].x * leftWeight * topWeight + corners[1].x * rightWeight * topWeight +
				corners[2].x * rightWeight * bottomWeight + corners[3].x * leftWeight * bottomWeight;
			result.y = corners[0].y * leftWeight * topWeight + corners[1].y * rightWeight * topWeight +
				corners[2].y * rightWeight * bottomWeight + corners[3].y * leftWeight * bottomWeight;
			result.z = corners[0].z * leftWeight * topWeight + corners[1].z * rightWeight * topWeight +
				corners[2].z * rightWeight * bottomWeight + corners[3].z * leftWeight * bottomWeight;
		result.u = corners[0].u * leftWeight * topWeight + corners[1].u * rightWeight * topWeight +
				corners[2].u * rightWeight * bottomWeight + corners[3].u * leftWeight * bottomWeight;
			result.v = corners[0].v * leftWeight * topWeight + corners[1].v * rightWeight * topWeight +
				corners[2].v * rightWeight * bottomWeight + corners[3].v * leftWeight * bottomWeight;
			return result;
		}
	}

	// Retains every referenced image channel in the pack object, without allocating space in the 32x32 atlas.
	std::shared_ptr<const ConnectedTexturePack> ConnectedTexturePack::Load(const QString& directory)
	{
		auto pack = std::make_shared<ConnectedTexturePack>();
		pack->textureDirectory = QFileInfo(QDir(directory).filePath("assets/minecraft/textures")).canonicalFilePath();
		pack->declarations.LoadDirectory(directory);
		const QString suffixes[3] = {".png", "_s.png", "_n.png"};
		for (const auto& rule : pack->declarations.Rules())
		{
			for (const QString& tile : rule.tiles)
			{
				if (pack->images.contains(tile))
				{
					continue;
				}
				std::array<QImage, 3> channels;
				for (int channel = 0; channel < 3; channel++)
				{
					QImage image(tile + suffixes[channel]);
					if (!image.isNull())
					{
						// Animated CTM scheduling is separate; retain the first square frame for this draw path.
						int frameHeight = std::min(image.width(), image.height());
						channels[channel] = image.copy(0, 0, image.width(), frameHeight);
					}
				}
				pack->images.insert(tile, channels);
			}
		}
		return pack;
	}

	ConnectedTextureDrawCache::~ConnectedTextureDrawCache() = default;

	// Validates the exact atlas triple and immutable pack instances used by this derived mesh.
	bool ConnectedTextureDrawCache::Matches(const std::array<IntType, 3>& selectedAtlases) const
	{
		if (selectedAtlases != atlases)
		{
			return false;
		}
		for (int channel = 0; channel < 3; channel++)
		{
			const Sprite* atlas = FindSprite(atlases[channel]);
			if (!atlas || atlas->connectedTextures != packs[channel])
			{
				return false;
			}
		}
		return true;
	}

	// Splits triangles by their selected tile triple; all untouched geometry stays on its original atlas.
	bool ConnectedTextureDrawCache::Build(const VertexBuffer& source, const std::array<IntType, 3>& selectedAtlases)
	{
		groups.clear();
		atlases = selectedAtlases;
		std::array<Sprite*, 3> atlasSprites;
		bool hasDynamicRules = false;
		for (int channel = 0; channel < 3; channel++)
		{
			atlasSprites[channel] = FindSprite(atlases[channel]);
			if (!atlasSprites[channel])
			{
				return false;
			}
			packs[channel] = atlasSprites[channel]->connectedTextures;
			if (packs[channel])
			{
				for (const auto& rule : packs[channel]->declarations.Rules())
				{
					if (!ConnectedTextureRules::IsAtlasReplacement(rule))
					{
						hasDynamicRules = true;
					}
				}
			}
		}
		if (!hasDynamicRules || source.ConnectedFaces().isEmpty())
		{
			return false;
		}
		QHash<quint64, int> faceGroups;
		QHash<quint64, quint16> faceSlots;
		QSet<quint64> replacedTriangles;
		QHash<QString, int> tileGroups;
		Group untouched;
		untouched.buffer = std::make_unique<VertexBuffer>();
		groups.push_back(std::move(untouched));
		auto ensureGroup = [&](const std::array<QString, 3>& selectedPaths, quint16 sourceSlot, bool isOverlay)
		{
			QString key = QString::number(sourceSlot);
			for (const QString& path : selectedPaths)
			{
				key += "|" + path;
			}
			int groupIndex = tileGroups.value(key, -1);
			if (groupIndex >= 0)
			{
				return groupIndex;
			}
			Group group;
			group.buffer = std::make_unique<VertexBuffer>();
			group.hasReplacement = true;
			group.overlay = isOverlay;
			for (int channel = 0; channel < 3; channel++)
			{
				QImage image;
				if (selectedPaths[channel].isEmpty())
				{
					const Sprite* atlas = atlasSprites[channel];
					image = BaseTile(*atlas, sourceSlot, channel);
				}
				else
				{
					image = packs[channel]->images.value(selectedPaths[channel])[channel];
				}
				if (image.isNull())
				{
					image = DefaultChannel(channel);
				}
				group.tiles[channel] = std::make_unique<Sprite>(image, QPoint());
			}
			groupIndex = static_cast<int>(groups.size());
			tileGroups.insert(key, groupIndex);
			groups.push_back(std::move(group));
			return groupIndex;
		};
		for (const auto& face : source.ConnectedFaces())
		{
			QString name = TextureName(face.textureSlot);
			std::array<TileSelection, 3> selections;
			std::array<QString, 3> paths;
			bool hasReplacement = false;
			bool hasCompact = false;
			bool hasOverlay = false;
			QString key = QString::number(face.textureSlot);
			for (int channel = 0; channel < 3; channel++)
			{
				if (packs[channel])
				{
					selections[channel] = SelectTile(*packs[channel], face, name);
					paths[channel] = selections[channel].path;
					hasCompact = hasCompact || selections[channel].compact;
					hasOverlay = hasOverlay || selections[channel].overlay;
				}
				hasReplacement = hasReplacement || !paths[channel].isEmpty();
				key += "|" + paths[channel];
			}
			if (hasOverlay)
			{
				if (face.meshIndex >= static_cast<quint32>(source.meshes.size()))
				{
					groups.clear();
					return false;
				}
				const Mesh<>* sourceMesh = source.meshes[face.meshIndex];
				if (face.firstVertex + 4 > sourceMesh->numVertices)
				{
					groups.clear();
					return false;
				}
				std::array<QString, 3> overlayPaths;
				for (int channel = 0; channel < 3; channel++)
				{
					overlayPaths[channel] = selections[channel].overlay ? paths[channel] : QString();
				}
				int overlayGroup = ensureGroup(overlayPaths, face.textureSlot, true);
				std::array<Vertex, 4> overlayCorners;
				for (int corner = 0; corner < 4; corner++)
				{
					overlayCorners[corner] = LocalVertex(sourceMesh->vertexData.Value(face.firstVertex + corner), face.textureSlot);
				}
				groups[overlayGroup].buffer->AddFace(overlayCorners[0], overlayCorners[1], overlayCorners[2], overlayCorners[3], 0, false, nullptr);
				continue;
			}
			if (!hasReplacement)
			{
				if (hasCompact)
				{
					for (int channel = 0; channel < 3; channel++)
					{
						if (selections[channel].matched && selections[channel].compact)
						{
							hasReplacement = true;
						}
					}
				}
				if (!hasReplacement)
				{
				continue;
				}
			}
			if (hasCompact)
			{
				if (face.meshIndex >= static_cast<quint32>(source.meshes.size()))
				{
					groups.clear();
					return false;
				}
				const Mesh<>* sourceMesh = source.meshes[face.meshIndex];
				if (face.firstVertex + 4 > sourceMesh->numVertices)
				{
					groups.clear();
					return false;
				}
				replacedTriangles.insert((quint64(face.meshIndex) << 32) | face.firstVertex);
				replacedTriangles.insert((quint64(face.meshIndex) << 32) | (face.firstVertex + 2));
				std::array<Vertex, 4> corners;
				for (int corner = 0; corner < 4; corner++)
				{
					corners[corner] = LocalVertex(sourceMesh->vertexData.Value(face.firstVertex + corner), face.textureSlot);
				}
				for (int quadrant = 0; quadrant < 4; quadrant++)
				{
					std::array<QString, 3> quadrantPaths;
					for (int channel = 0; channel < 3; channel++)
					{
						quadrantPaths[channel] = selections[channel].compact ? selections[channel].compactPaths[quadrant] : paths[channel];
						if (quadrantPaths[channel].startsWith('<'))
						{
							quadrantPaths[channel].clear();
						}
					}
					int groupIndex = ensureGroup(quadrantPaths, face.textureSlot, false);
					int quadrantX = quadrant % 2;
					int quadrantY = quadrant / 2;
					float left = static_cast<float>(quadrantX) * 0.5f;
					float right = left + 0.5f;
					float top = static_cast<float>(quadrantY) * 0.5f;
					float bottom = top + 0.5f;
					Vertex first = InterpolateVertex(corners, left, top);
					Vertex second = InterpolateVertex(corners, right, top);
					Vertex third = InterpolateVertex(corners, right, bottom);
					Vertex fourth = InterpolateVertex(corners, left, bottom);
					first.u = (first.u - left) * 2.0f;
					second.u = (second.u - left) * 2.0f;
					third.u = (third.u - left) * 2.0f;
					fourth.u = (fourth.u - left) * 2.0f;
					first.v = (first.v - top) * 2.0f;
					second.v = (second.v - top) * 2.0f;
					third.v = (third.v - top) * 2.0f;
					fourth.v = (fourth.v - top) * 2.0f;
					groups[groupIndex].buffer->AddFace(first, second, third, fourth, 0, false, nullptr);
				}
				continue;
			}
			int groupIndex = tileGroups.value(key, -1);
			if (groupIndex < 0)
			{
				Group group;
				group.buffer = std::make_unique<VertexBuffer>();
				group.hasReplacement = true;
				for (int channel = 0; channel < 3; channel++)
				{
					QImage image;
					if (paths[channel].isEmpty())
					{
						image = BaseTile(*atlasSprites[channel], face.textureSlot, channel);
					}
					else
					{
						image = packs[channel]->images.value(paths[channel])[channel];
					}
					if (image.isNull())
					{
						image = DefaultChannel(channel);
					}
					group.tiles[channel] = std::make_unique<Sprite>(image, QPoint());
				}
				groupIndex = static_cast<int>(groups.size());
				tileGroups.insert(key, groupIndex);
				groups.push_back(std::move(group));
			}
			for (quint32 corner = 0; corner < 4; corner++)
			{
				quint64 address = (quint64(face.meshIndex) << 32) | (face.firstVertex + corner);
				faceGroups.insert(address, groupIndex);
				faceSlots.insert(address, face.textureSlot);
			}
		}
		if (tileGroups.isEmpty())
		{
			groups.clear();
			return false;
		}
		for (int meshIndex = 0; meshIndex < source.meshes.size(); meshIndex++)
		{
			const Mesh<>* mesh = source.meshes[meshIndex];
			if (mesh->vertexData.Size() != mesh->numVertices || mesh->indexData.Size() != mesh->numIndices)
			{
				groups.clear();
				return false;
			}
			for (IntType index = 0; index + 2 < mesh->numIndices; index += 3)
			{
				quint32 firstIndex = mesh->indexData.Value(index);
				quint64 triangleAddress = (quint64(meshIndex) << 32) | firstIndex;
				if (replacedTriangles.contains(triangleAddress))
				{
					continue;
				}
				quint64 address = (quint64(meshIndex) << 32) | firstIndex;
				int groupIndex = faceGroups.value(address, 0);
				std::array<Vertex, 3> vertices;
				for (int corner = 0; corner < 3; corner++)
				{
					quint32 vertexIndex = mesh->indexData.Value(index + corner);
					vertices[corner] = mesh->vertexData.Value(vertexIndex);
					if (groupIndex != 0)
					{
						vertices[corner] = LocalVertex(vertices[corner], faceSlots.value(address));
					}
				}
				groups[groupIndex].buffer->AddTriangle(vertices[0], vertices[1], vertices[2]);
			}
		}
		for (Group& group : groups)
		{
			group.buffer->Complete();
		}
		return true;
	}

	// Renders with the same blend/material state as the caller, preserving native and shader-pack capture paths.
	void ConnectedTextureDrawCache::Render() const
	{
		for (const Group& group : groups)
		{
			if (group.buffer->numIndices == 0)
			{
				continue;
			}
			IntType diffuse = group.hasReplacement ? group.tiles[0]->id : atlases[0];
			IntType material = group.hasReplacement ? group.tiles[1]->id : atlases[1];
			IntType normal = group.hasReplacement ? group.tiles[2]->id : atlases[2];
			render_set_texture(diffuse);
			render_set_texture(material, "Material");
			render_set_texture(normal, "Normal");
			vertex_submit(group.buffer->id, pr_trianglelist, -1);
		}
		render_set_texture(atlases[0]);
		render_set_texture(atlases[1], "Material");
		render_set_texture(atlases[2], "Normal");
	}

	// Associates one immutable rule/image snapshot with the three resource atlas sprites.
	void ctm_attach_pack(IntType diffuse, IntType material, IntType normal, StringType directory)
	{
		auto pack = ConnectedTexturePack::Load(directory.QStr());
		const IntType atlasIds[3] = {diffuse, material, normal};
		for (IntType atlasId : atlasIds)
		{
			if (Sprite* atlas = FindSprite(atlasId))
			{
				atlas->connectedTextures = pack;
			}
		}
	}

	// Selects tiles for the current resource triple without changing the shared source scenery geometry.
	void ctm_render_vbuffer(IntType bufferId, IntType diffuse, IntType material, IntType normal)
	{
		VertexBuffer* source = FindVertexBuffer(bufferId);
		if (!source || source->ConnectedFaces().isEmpty())
		{
			vertex_submit(bufferId, pr_trianglelist, -1);
			return;
		}
		std::array<IntType, 3> atlases = {diffuse, material, normal};
		if (!source->connectedDrawCache || !source->connectedDrawCache->Matches(atlases))
		{
			// Prior draws may still reference the old derived assets when resources alternate within one frame.
			submit_batch();
			auto cache = std::make_shared<ConnectedTextureDrawCache>();
			cache->Build(*source, atlases);
			source->connectedDrawCache = cache;
		}
		if (source->connectedDrawCache->groups.empty())
		{
			vertex_submit(bufferId, pr_trianglelist, -1);
			return;
		}
		source->connectedDrawCache->Render();
	}
}
