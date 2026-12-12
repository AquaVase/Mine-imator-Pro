#include "World.hpp"
#include "Asset/ConnectedTextureMesh.hpp"
#include "Asset/VertexBuffer.hpp"
#include <QScopeGuard>
#include <cmath>

namespace CppProject
{
	namespace
	{
		// Stores the original Minecraft identity and pillar axis of one native state in a builder thread.
		struct StateIdentity
		{
			QString minecraftId;
			QMap<QString, QString> properties;
			quint8 axis = 0;
		};

		// Decodes one native state property using const map access; workers must never insert missing keys.
		VarType StateValue(const obj_block& block, uint16_t stateId, const StringType& name)
		{
			if (block.states_map == null_)
			{
				return {};
			}
			const Map& definitions = DsMap(block.states_map);
			const auto* definition = ObjTypeOpt(obj_block_state, definitions.Value(name));
			if (!definition || definition->value_id <= 0 || definition->value_amount <= 0)
			{
				return {};
			}
			IntType factor = static_cast<IntType>(definition->value_id);
			IntType count = static_cast<IntType>(definition->value_amount);
			return definition->value_name.Value((stateId / factor) % count);
		}

		// Matches a Minecraft identity's property constraints without mutating shared GML maps on worker threads.
		bool MatchesIdentity(const obj_block& block, uint16_t stateId, const ArrType& variables)
		{
			for (IntType property = 0; property + 1 < variables.Size(); property += 2)
			{
				StringType name = variables.Value(property);
				VarType actual = StateValue(block, stateId, name);
				const VarType& expected = variables.Value(property + 1);
				bool hasMatch = actual == expected;
				if (expected.IsArray())
				{
					hasMatch = false;
					const ArrType& alternatives = expected.Arr();
					for (IntType alternative = 0; alternative < alternatives.Size(); alternative++)
					{
						hasMatch = hasMatch || actual == alternatives.Value(alternative);
					}
				}
				if (!hasMatch)
				{
					return false;
				}
			}
			return true;
		}

		// Enumerates native property names through const storage, without sharing mutable GML map iterators.
		QStringList PropertyNames(const obj_block& block)
		{
			QStringList names;
			if (block.states_map == null_)
			{
				return names;
			}
			const Map& definitions = DsMap(block.states_map);
			if (definitions.GetType() == Map::HASH_STRING)
			{
				const auto& properties = static_cast<const StringHashMap&>(definitions).hash;
				for (auto property = properties.cbegin(); property != properties.cend(); ++property)
				{
					names.append(property.key().QStr());
				}
			}
			else
			{
				for (auto property = definitions.map.cbegin(); property != definitions.map.cend(); ++property)
				{
					names.append(property.key().ToStr().QStr());
				}
			}
			return names;
		}

		// Memoizes native-state decoding within one builder thread; new builder objects reset the cache.
		const StateIdentity& GetIdentity(const obj_builder_thread& thread, const BuilderState& state)
		{
			static thread_local IntType ownerId = -1;
			static thread_local QHash<quint32, StateIdentity> identities;
			if (ownerId != thread.id)
			{
				identities.clear();
				ownerId = thread.id;
			}
			quint32 key = (quint32(state.blockId) << 16) | state.stateId;
			auto found = identities.constFind(key);
			if (found != identities.cend())
			{
				return found.value();
			}
			StateIdentity identity;
			const obj_block* block = Builder::blocks.Value(state.blockId);
			if (block)
			{
				for (const QString& name : PropertyNames(*block))
				{
					VarType value = StateValue(*block, state.stateId, StringType(name));
					QString text = value.IsBool() ? (value.ToBool() ? "true" : "false") : value.ToStr().QStr();
					identity.properties.insert(name, text);
				}
				// Leaf species and other Minecraft blocks can share one native block object.
				const ArrType& names = block->mc_ids;
				for (IntType nameIndex = 0; nameIndex < names.Size(); nameIndex++)
				{
					StringType name = names.Value(nameIndex);
					ArrType variables = Builder::mcBlockIdStateVarsMap.value(name, ArrType());
					if (MatchesIdentity(*block, state.stateId, variables))
					{
						identity.minecraftId = name.QStr();
						break;
					}
				}
				VarType axis = StateValue(*block, state.stateId, "axis");
				if (axis == "z")
				{
					identity.axis = 1;
				}
				else if (axis == "x")
				{
					identity.axis = 2;
				}
			}
			if (identity.minecraftId.isEmpty())
			{
				identity.minecraftId = "native:" + QString::number(state.blockId) + ":" + QString::number(state.stateId);
			}
			auto inserted = identities.insert(key, identity);
			return inserted.value();
		}

		// Uses original world-palette properties when present, preserving values the native model does not understand.
		ConnectedTextureRules::BlockState DescribeState(const obj_builder_thread& thread, const Section& section,
			const BuilderState& state)
		{
			if (state.sourceState > 0 && state.sourceState <= static_cast<quint32>(section.builder.sourceStates.size()))
			{
				return section.builder.sourceStates[static_cast<int>(state.sourceState - 1)];
			}
			StateIdentity native = GetIdentity(thread, state);
			ConnectedTextureRules::BlockState descriptor;
			descriptor.name = ConnectedTextureRules::BlockName(native.minecraftId);
			descriptor.properties = native.properties;
			if (state.waterlogged || descriptor.properties.contains("waterlogged"))
			{
				descriptor.properties.insert("waterlogged", state.waterlogged ? "true" : "false");
			}
			return descriptor;
		}

		// Finds the linked-random seed height within imported scenery, matching the reference's stop after reaching Y <= 0.
		std::optional<qint64> LinkedRandomHeight(const obj_builder_thread& thread, WorldVec current, const QString& blockName)
		{
			if (blockName.isEmpty())
			{
				return {};
			}
			qint64 height = current.z + Builder::minecraftOrigin.y;
			while (current.z > 0)
			{
				current.z--;
				Section* section = Builder::GetSection(current);
				if (!section)
				{
					break;
				}
				const BuilderState& state = section->GetBuilderState(current);
				if (state.blockId == 0 || DescribeState(thread, *section, state).name != blockName)
				{
					break;
				}
				height = current.z + Builder::minecraftOrigin.y;
				if (height <= 0)
				{
					break;
				}
			}
			return height;
		}

		// Finds a static atlas slot from a face's center; returns -1 for coordinates outside the native atlas.
		int TextureSlot(RealType horizontal, RealType vertical)
		{
			if (!std::isfinite(horizontal) || !std::isfinite(vertical) || horizontal < 0 || vertical < 0 ||
				horizontal >= 1 || vertical >= 1)
			{
				return -1;
			}
			return static_cast<int>(vertical * 32) * 32 + static_cast<int>(horizontal * 32);
		}

		// Returns the first face icon of a model using its already resolved, world-oriented atlas coordinates.
		int ModelTextureSlot(const obj_block_render_model& model, IntType direction)
		{
			for (IntType elementIndex = 0; elementIndex < model.element_amount; elementIndex++)
			{
				const auto* element = ObjType(obj_block_render_element, model.element.Value(elementIndex));
				bool isRendered = false;
				IntType buffer = 0;
				IntType customBuffer = null_;
				RealType horizontal = 0;
				RealType vertical = 0;
				// The arithmetic mean is inside the source tile even when its four UV corners are rotated.
				switch (direction)
				{
					case e_dir_EAST:
						isRendered = element->face_render_xp;
						buffer = element->face_block_vbuffer_xp;
						customBuffer = element->face_vbuffer_xp;
						horizontal = (element->face_uv_xp_0_x.ToReal() + element->face_uv_xp_1_x.ToReal() + element->face_uv_xp_2_x.ToReal() + element->face_uv_xp_3_x.ToReal()) / 4;
						vertical = (element->face_uv_xp_0_y.ToReal() + element->face_uv_xp_1_y.ToReal() + element->face_uv_xp_2_y.ToReal() + element->face_uv_xp_3_y.ToReal()) / 4;
						break;
					case e_dir_WEST:
						isRendered = element->face_render_xn;
						buffer = element->face_block_vbuffer_xn;
						customBuffer = element->face_vbuffer_xn;
						horizontal = (element->face_uv_xn_0_x.ToReal() + element->face_uv_xn_1_x.ToReal() + element->face_uv_xn_2_x.ToReal() + element->face_uv_xn_3_x.ToReal()) / 4;
						vertical = (element->face_uv_xn_0_y.ToReal() + element->face_uv_xn_1_y.ToReal() + element->face_uv_xn_2_y.ToReal() + element->face_uv_xn_3_y.ToReal()) / 4;
						break;
					case e_dir_SOUTH:
						isRendered = element->face_render_yp;
						buffer = element->face_block_vbuffer_yp;
						customBuffer = element->face_vbuffer_yp;
						horizontal = (element->face_uv_yp_0_x.ToReal() + element->face_uv_yp_1_x.ToReal() + element->face_uv_yp_2_x.ToReal() + element->face_uv_yp_3_x.ToReal()) / 4;
						vertical = (element->face_uv_yp_0_y.ToReal() + element->face_uv_yp_1_y.ToReal() + element->face_uv_yp_2_y.ToReal() + element->face_uv_yp_3_y.ToReal()) / 4;
						break;
					case e_dir_NORTH:
						isRendered = element->face_render_yn;
						buffer = element->face_block_vbuffer_yn;
						customBuffer = element->face_vbuffer_yn;
						horizontal = (element->face_uv_yn_0_x.ToReal() + element->face_uv_yn_1_x.ToReal() + element->face_uv_yn_2_x.ToReal() + element->face_uv_yn_3_x.ToReal()) / 4;
						vertical = (element->face_uv_yn_0_y.ToReal() + element->face_uv_yn_1_y.ToReal() + element->face_uv_yn_2_y.ToReal() + element->face_uv_yn_3_y.ToReal()) / 4;
						break;
					case e_dir_UP:
						isRendered = element->face_render_zp;
						buffer = element->face_block_vbuffer_zp;
						customBuffer = element->face_vbuffer_zp;
						horizontal = (element->face_uv_zp_0_x.ToReal() + element->face_uv_zp_1_x.ToReal() + element->face_uv_zp_2_x.ToReal() + element->face_uv_zp_3_x.ToReal()) / 4;
						vertical = (element->face_uv_zp_0_y.ToReal() + element->face_uv_zp_1_y.ToReal() + element->face_uv_zp_2_y.ToReal() + element->face_uv_zp_3_y.ToReal()) / 4;
						break;
					case e_dir_DOWN:
						isRendered = element->face_render_zn;
						buffer = element->face_block_vbuffer_zn;
						customBuffer = element->face_vbuffer_zn;
						horizontal = (element->face_uv_zn_0_x.ToReal() + element->face_uv_zn_1_x.ToReal() + element->face_uv_zn_2_x.ToReal() + element->face_uv_zn_3_x.ToReal()) / 4;
						vertical = (element->face_uv_zn_0_y.ToReal() + element->face_uv_zn_1_y.ToReal() + element->face_uv_zn_2_y.ToReal() + element->face_uv_zn_3_y.ToReal()) / 4;
						break;
				}
				if (isRendered && customBuffer == null_ && buffer != e_block_vbuffer_ANIMATED && buffer != e_block_vbuffer_WATER)
				{
					return TextureSlot(horizontal, vertical);
				}
			}
			return -1;
		}

		// Finds a neighbor's first icon for a face, including multipart model lists.
		int NeighborTextureSlot(Section& section, const WorldVec& position, IntType direction)
		{
			IntType modelIndex = section.GetRenderModel(position);
			if (modelIndex > 0)
			{
				const auto* model = Builder::renderModels.Value(modelIndex);
				return model ? ModelTextureSlot(*model, direction) : -1;
			}
			if (modelIndex < 0)
			{
				const ArrType& parts = section.builder.renderModelMultipartIds.Value(-modelIndex);
				for (IntType partIndex = 0; partIndex < parts.Size(); partIndex++)
				{
					const auto* model = Builder::renderModels.Value(parts.Value(partIndex));
					int slot = model ? ModelTextureSlot(*model, direction) : -1;
					if (slot >= 0)
					{
						return slot;
					}
				}
			}
			return -1;
		}

		// Normalizes the sheet's alpha/opaque duplicates before comparing Minecraft texture identities.
		QString TextureName(const List& textures, int slot)
		{
			if (slot < 0 || slot >= textures.vec.size())
			{
				return {};
			}
			QString name = textures.Value(slot).ToStr().QStr();
			name.remove(" opaque");
			name.remove(" noalpha");
			return name;
		}
	}

	// Captures static model faces in Minecraft coordinates, without selecting or registering any resource-pack rule.
	bool Builder::CaptureConnectedFace(const obj_builder_thread& thread, IntType direction,
		const std::array<Vertex, 4>& vertices, ConnectedTextureFace& face)
	{
		if (direction < 0 || direction >= e_dir_amount || sections.Size() == 0)
		{
			return false;
		}
		const auto* builder = ObjType(obj_builder, global::mc_builder);
		bool hasStaticBuffer = false;
		for (IntType depth = 0; depth < e_block_depth_amount; depth++)
		{
			for (IntType layer = 0; layer < e_block_vbuffer_amount; layer++)
			{
				if (layer != e_block_vbuffer_ANIMATED && layer != e_block_vbuffer_WATER &&
					builder->vbuffer.Value(depth).Value(layer) == thread.block_vbuffer_current)
				{
					hasStaticBuffer = true;
				}
			}
		}
		if (!hasStaticBuffer)
		{
			return false;
		}
		RealType horizontal = 0;
		RealType vertical = 0;
		for (const Vertex& vertex : vertices)
		{
			horizontal += vertex.u / 4;
			vertical += vertex.v / 4;
		}
		int slot = TextureSlot(horizontal, vertical);
		RealType leftUv = (slot % 32) / 32.0;
		RealType topUv = (slot / 32) / 32.0;
		for (const Vertex& vertex : vertices)
		{
			if (vertex.u < leftUv - 0.000001 || vertex.u > leftUv + 1.0 / 32 + 0.000001 ||
				vertex.v < topUv - 0.000001 || vertex.v > topUv + 1.0 / 32 + 0.000001)
			{
				return false;
			}
		}
		const auto* assets = ObjType(obj_minecraft_assets, global::mc_assets);
		const List& textures = DsList(assets->block_texture_list);
		QString sourceTexture = TextureName(textures, slot);
		if (sourceTexture.isEmpty())
		{
			return false;
		}
		WorldVec current(thread.build_pos_x, thread.build_pos_y, thread.build_pos_z);
		Section* currentSection = GetSection(current);
		const BuilderState& state = currentSection->GetBuilderState(current);
		StateIdentity identity = GetIdentity(thread, state);
		face.blockState = DescribeState(thread, *currentSection, state);
		face.linkedHeight = LinkedRandomHeight(thread, current, face.blockState.name);
		face.position = {current.x + minecraftOrigin.x, current.z + minecraftOrigin.y, current.y + minecraftOrigin.z};
		face.textureSlot = static_cast<quint16>(slot);
		face.axis = identity.axis;
		static const quint8 minecraftFaces[e_dir_amount] = {5, 4, 3, 2, 1, 0};
		face.face = minecraftFaces[direction];
		for (int neighborZ = -1; neighborZ <= 1; neighborZ++)
		{
			for (int neighborY = -1; neighborY <= 1; neighborY++)
			{
				for (int neighborX = -1; neighborX <= 1; neighborX++)
				{
					// Convert Minecraft Y-up offsets to the native builder's Z-up coordinates.
					WorldVec adjacent(current.x + neighborX, current.y + neighborZ, current.z + neighborY);
					if (adjacent.x < 0 || adjacent.y < 0 || adjacent.z < 0 || adjacent.x >= thread.build_size_x ||
						adjacent.y >= thread.build_size_y || adjacent.z >= thread.build_size_z)
					{
						continue;
					}
					Section* section = GetSection(adjacent);
					if (!section)
					{
						continue;
					}
					const BuilderState& neighbor = section->GetBuilderState(adjacent);
					if (neighbor.blockId == 0)
					{
						continue;
					}
					int bitIndex = (neighborZ + 1) * 9 + (neighborY + 1) * 3 + neighborX + 1;
					quint32 bit = quint32(1) << bitIndex;
					ConnectedTextureRules::BlockState neighborState = DescribeState(thread, *section, neighbor);
					if (neighborState.name == face.blockState.name && !neighborState.name.isEmpty())
					{
						face.matchingBlocks |= bit;
					}
					bool hasSameState = neighbor.blockId == state.blockId && neighbor.stateId == state.stateId &&
						neighbor.waterlogged == state.waterlogged;
					if (state.sourceState != 0 || neighbor.sourceState != 0)
					{
						hasSameState = hasSameState && neighborState.name == face.blockState.name &&
							neighborState.properties == face.blockState.properties;
					}
					if (hasSameState)
					{
						face.matchingStates |= bit;
						face.matchingTiles |= bit;
					}
					else
					{
						int neighborSlot = NeighborTextureSlot(*section, adjacent, direction);
						if (TextureName(textures, neighborSlot) == sourceTexture)
						{
							face.matchingTiles |= bit;
						}
					}
				}
			}
		}
		return true;
	}

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
	// Generates actual block faces on two builder lanes and checks completed offsets and cache persistence.
	std::unique_ptr<VertexBuffer> Builder::CreateConnectedTextureFixture(QString& error, const QString& blockName,
		ConnectedTextureFixture layout)
	{
		obj_block* fixtureBlock = mcBlockIdObjMap.value(StringType(blockName));
		if (!fixtureBlock || sections.Size() != 0)
		{
			error = "Connected texture fixture requires loaded " + blockName + " assets and an idle builder.";
			return {};
		}
		obj_builder* builder = ObjType(obj_builder, global::mc_builder);
		ArrType originalBuffers = builder->vbuffer;
		WorldVec originalOffset = offset;
		WorldVec originalOrigin = minecraftOrigin;
		WorldVec originalSectionsDim = sectionsDim;
		IntType originalSectionsXY = sectionsXY;
		VarType originalMultithreaded = builder->build_multithreaded;
		VarType originalEdges = builder->build_edges;
		// Restores the loaded project's builder state even when a fixture check exits early.
		auto restore = qScopeGuard([&]
		{
			builder->vbuffer = originalBuffers;
			builder->build_multithreaded = originalMultithreaded;
			builder->build_edges = originalEdges;
			sections.FreeData();
			offset = originalOffset;
			minecraftOrigin = originalOrigin;
			sectionsDim = originalSectionsDim;
			sectionsXY = originalSectionsXY;
		});
		offset = {0, 0, 0};
		minecraftOrigin = {-2, 5, -3};
		sectionsDim = {1, 1, 1};
		sectionsXY = 1;
		bool hasVerticalPlane = layout != ConnectedTextureFixture::Floor;
		WorldVec dimensions = hasVerticalPlane ? WorldVec(3, 3, 1) : WorldVec(3, 1, 3);
		Section fixture({0, 0, 0}, dimensions);
		sections.Alloc(1);
		sections[0] = &fixture;
		BuilderState state;
		state.blockId = static_cast<uint16_t>(fixtureBlock->block_id);
		state.stateId = static_cast<uint16_t>(fixtureBlock->default_state_id);
		ArrType variables = mcBlockIdStateVarsMap.value(StringType(blockName), ArrType());
		if (variables.Size() > 0)
		{
			ArrType defaults = block_get_state_id_state_vars(fixtureBlock->id, state.stateId);
			for (IntType property = 0; property + 1 < variables.Size(); property += 2)
			{
				IntType target = 0;
				for (; target + 1 < defaults.Size(); target += 2)
				{
					if (defaults.Value(target) == variables.Value(property))
					{
						break;
					}
				}
				defaults[target] = variables.Value(property);
				defaults[target + 1] = variables.Value(property + 1);
			}
			state.stateId = static_cast<uint16_t>(block_get_state_id(fixtureBlock->id, defaults));
		}
		uint16_t palette = fixture.AddBuilderState(state);
		uint16_t air = fixture.AddBuilderState({0, 0, false});
		for (IntType position = 0; position < 9; position++)
		{
			bool isCrossCorner = layout == ConnectedTextureFixture::Cross && position % 3 != 1 && position / 3 != 1;
			fixture.builder.paletteIndices[position] = isCrossCorner ? air : palette;
		}
		auto buffer = std::make_unique<VertexBuffer>();
		for (IntType depth = 0; depth < e_block_depth_amount; depth++)
		{
			for (IntType layer = 0; layer < e_block_vbuffer_amount; layer++)
			{
				builder->vbuffer[depth][layer] = buffer->id;
			}
		}
		builder->build_multithreaded = null_;
		builder->build_edges = true;
		std::array<obj_builder_thread, 2> threads;
		for (IntType lane = 0; lane < 2; lane++)
		{
			threads[lane].threadid = lane;
			threads[lane].build_size_x = 3;
			threads[lane].build_size_y = fixture.builder.size.y;
			threads[lane].build_size_z = fixture.builder.size.z;
			threads[lane].build_size_xy = fixture.builder.sizeXY;
			threads[lane].build_size_total = 9;
		}
		for (IntType position = 0; position < 9; position++)
		{
			Scope<obj_builder_thread> scope(&threads[position % 2]);
			builder_thread_set_pos(scope, position);
			builder_set_model(scope);
		}
		for (IntType position = 0; position < 9; position++)
		{
			Scope<obj_builder_thread> scope(&threads[position % 2]);
			builder_thread_set_pos(scope, position);
			builder_generate(scope);
		}
		buffer->Complete();
		int expectedFaces = layout == ConnectedTextureFixture::Cross ? 22 : 30;
		if (buffer->numIndices != expectedFaces * 6 || buffer->ConnectedFaces().size() != expectedFaces)
		{
			error = "The production CTM fixture did not retain its expected visible quads.";
			return {};
		}
		bool hasVerifiedCenter = false;
		ConnectedTextureRules::Face centerFace = hasVerticalPlane ? ConnectedTextureRules::Face::North : ConnectedTextureRules::Face::Up;
		ConnectedTextureRules::Position centerPosition = hasVerticalPlane ? ConnectedTextureRules::Position({-1, 6, -3}) :
			ConnectedTextureRules::Position({-1, 5, -2});
		for (const auto& face : buffer->ConnectedFaces())
		{
			if (face.face == quint8(centerFace) && face.position == centerPosition)
			{
				hasVerifiedCenter = true;
				for (qint64 neighborX = -1; neighborX <= 1; neighborX++)
				{
					for (qint64 neighborRow = -1; neighborRow <= 1; neighborRow++)
					{
						ConnectedTextureRules::Position offset = {neighborX, hasVerticalPlane ? neighborRow : 0,
							hasVerticalPlane ? 0 : neighborRow};
						bool expectsConnection = layout != ConnectedTextureFixture::Cross || neighborX == 0 || neighborRow == 0;
						if (face.IsConnected(ConnectedTextureRules::Connect::Block, offset) != expectsConnection ||
							face.IsConnected(ConnectedTextureRules::Connect::State, offset) != expectsConnection ||
							face.IsConnected(ConnectedTextureRules::Connect::Tile, offset) != expectsConnection)
						{
							error = "CTM generation lost an in-plane center neighbor.";
							return {};
						}
					}
				}
			}
		}
		if (!hasVerifiedCenter)
		{
			error = "CTM generation lost the absolute Minecraft selection origin.";
			return {};
		}
		QByteArray data;
		QDataStream output(&data, QIODevice::WriteOnly);
		buffer->Write(output);
		buffer->WriteConnectedFaces(output);
		if (buffer->GetWriteBytes() != data.size())
		{
			error = "CTM cache allocation does not include its variable-length block-state records.";
			return {};
		}
		QDataStream input(data);
		auto restored = std::make_unique<VertexBuffer>(input, true);
		if (!restored->ReadConnectedFaces(input) || restored->ConnectedFaces().size() != expectedFaces)
		{
			error = "CTM geometry/cache round trip failed.";
			return {};
		}
		for (int faceIndex = 0; faceIndex < expectedFaces; faceIndex++)
		{
			const auto& original = buffer->ConnectedFaces()[faceIndex];
			const auto& loaded = restored->ConnectedFaces()[faceIndex];
			if (loaded.position != original.position || loaded.firstVertex != original.firstVertex ||
				loaded.meshIndex != original.meshIndex || loaded.matchingBlocks != original.matchingBlocks ||
				loaded.matchingStates != original.matchingStates || loaded.matchingTiles != original.matchingTiles ||
				loaded.textureSlot != original.textureSlot || loaded.face != original.face || loaded.axis != original.axis ||
				loaded.blockState.name != original.blockState.name || loaded.blockState.properties != original.blockState.properties ||
				loaded.linkedHeight != original.linkedHeight)
			{
				error = "CTM cache changed a face's geometry address or neighborhood.";
				return {};
			}
		}
		// Format 5 stored only the fixed 48-byte prefix of each face, with no block-state strings.
		QByteArray legacyData;
		QDataStream legacyOutput(&legacyData, QIODevice::WriteOnly);
		legacyOutput << quint32(buffer->ConnectedFaces().size());
		for (const auto& face : buffer->ConnectedFaces())
		{
			QByteArray record;
			QDataStream recordOutput(&record, QIODevice::WriteOnly);
			face.Write(recordOutput);
			legacyOutput.writeRawData(record.constData(), 48);
		}
		QDataStream legacyInput(legacyData);
		if (!restored->ReadConnectedFaces(legacyInput, 5) || !legacyInput.atEnd() ||
			restored->ConnectedFaces().size() != expectedFaces)
		{
			error = "CTM format 5 compatibility failed.";
			return {};
		}
		for (int faceIndex = 0; faceIndex < expectedFaces; faceIndex++)
		{
			const auto& original = buffer->ConnectedFaces()[faceIndex];
			const auto& legacy = restored->ConnectedFaces()[faceIndex];
			if (!legacy.blockState.name.isEmpty() || !legacy.blockState.properties.isEmpty() || legacy.linkedHeight.has_value() ||
				legacy.position != original.position || legacy.matchingStates != original.matchingStates)
			{
				error = "Legacy CTM cache changed connectivity or invented block-state context.";
				return {};
			}
		}
		QByteArray trailer;
		QDataStream trailerOutput(&trailer, QIODevice::WriteOnly);
		buffer->WriteConnectedFaces(trailerOutput);
		QDataStream currentInput(trailer);
		if (!restored->ReadConnectedFaces(currentInput))
		{
			error = "CTM cache could not restore current state descriptors after a legacy record.";
			return {};
		}
		trailer.chop(1);
		QDataStream truncated(trailer);
		if (restored->ReadConnectedFaces(truncated) || restored->ConnectedFaces().size() != expectedFaces)
		{
			error = "CTM cache accepted a truncated trailer or changed existing metadata on failure.";
			return {};
		}
		QByteArray duplicateData;
		QDataStream duplicateOutput(&duplicateData, QIODevice::WriteOnly);
		duplicateOutput << quint32(2);
		buffer->ConnectedFaces().first().Write(duplicateOutput);
		buffer->ConnectedFaces().first().Write(duplicateOutput);
		QDataStream duplicateInput(duplicateData);
		if (restored->ReadConnectedFaces(duplicateInput) || restored->ConnectedFaces().size() != expectedFaces)
		{
			error = "CTM cache accepted overlapping quad records.";
			return {};
		}
		return restored;
	}
#endif
}
