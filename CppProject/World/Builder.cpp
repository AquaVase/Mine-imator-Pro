#include "World.hpp"

#include "AppHandler.hpp"
#include "Asset/VertexBuffer.hpp"
#include "Asset/Buffer.hpp"
#include "GZIP.hpp"
#include <QScopeGuard>
#include <memory>

#define BLOCK_MESH_CACHE_ENABLED 1
#define BLOCK_MESH_CACHE_FORMAT 7

namespace CppProject
{
	Heap<Section*> Builder::sections;
	WorldVec Builder::size, Builder::offset = { 0, 0, 0 }, Builder::sectionsDim;
	WorldVec Builder::minecraftOrigin = {0, 0, 0};
	IntType Builder::sectionsXY;
	QHash<StringType, obj_block*> Builder::mcBlockIdObjMap, Builder::filteredMcBlockIdObjMap;
	QHash<StringType, ArrType> Builder::mcBlockIdStateVarsMap;
	Heap<obj_block*> Builder::blocks;
	Heap<obj_block_render_model*> Builder::renderModels;
	obj_block* Builder::filteredMcLegacyBlockIdObj[256][16];

	Section* Builder::GetSection(const WorldVec& pos)
	{
		IntType sectionX, sectionY, sectionZ, sectionPos;
		WorldVec posOffset = pos + offset;
		sectionX = posOffset.x >> 4;
		sectionY = posOffset.y >> 4;
		sectionZ = posOffset.z >> 4;
		sectionPos = sectionZ * Builder::sectionsXY + sectionY * Builder::sectionsDim.x + sectionX;

		return Builder::sections.Value(sectionPos);
	}

	void builder_create_buffers(Scope<obj_builder> self)
	{
		Builder::minecraftOrigin = {0, 0, 0};
		// Get dimensions from given x/y/z size with offset
		Builder::size = {
			self->build_size_x,
			self->build_size_y,
			self->build_size_z
		};
		WorldVec sizeOffset = Builder::size + Builder::offset;
		Builder::sectionsDim = {
			(IntType)ceilf((RealType)sizeOffset.x / SECTION_SIZE),
			(IntType)ceilf((RealType)sizeOffset.y / SECTION_SIZE),
			(IntType)ceilf((RealType)sizeOffset.z / SECTION_SIZE)
		};
		Builder::sectionsXY = Builder::sectionsDim.x * Builder::sectionsDim.y;
		IntType sectionsTotal = Builder::sectionsDim.x * Builder::sectionsDim.y * Builder::sectionsDim.z;
		Builder::sections.Alloc(sectionsTotal);

		// Add empty sections if no world is loaded
		if (!World::regions.size())
		{
			// Size of last section(s) in each axis
			IntType lastSizeX = self->build_size_x % SECTION_SIZE;
			IntType lastSizeY = self->build_size_y % SECTION_SIZE;
			IntType lastSizeZ = self->build_size_z % SECTION_SIZE;
			if (!lastSizeX)
				lastSizeX = SECTION_SIZE;
			if (!lastSizeY)
				lastSizeY = SECTION_SIZE;
			if (!lastSizeZ)
				lastSizeZ = SECTION_SIZE;

			// Check if single block
			BuilderState singleEntry;
			if (self->build_single_block != null_)
				singleEntry = {
					(uint16_t)ObjType(obj_block, self->build_single_block)->block_id,
					(uint16_t)self->build_single_stateid,
					false
			};

			IntType s = 0;
			for (IntType z = 0; z < Builder::sectionsDim.z; z++)
			for (IntType y = 0; y < Builder::sectionsDim.y; y++)
			for (IntType x = 0; x < Builder::sectionsDim.x; x++, s++)
			{
				Section* section = new Section(
					{ x * SECTION_SIZE,
					  z * SECTION_SIZE,
					  y * SECTION_SIZE },
					{ (x < Builder::sectionsDim.x - 1) ? SECTION_SIZE : lastSizeX,
					  (z < Builder::sectionsDim.z - 1) ? SECTION_SIZE : lastSizeZ,
					  (y < Builder::sectionsDim.y - 1) ? SECTION_SIZE : lastSizeY }
				);
				if (self->build_single_block != null_)
					section->AddBuilderState(singleEntry);
				Builder::sections[s] = section;
			}
		}
	}

	void builder_thread_set_pos(Scope<obj_builder_thread> self, IntType position)
	{
		// Separate function to make sure the integer mod/division are used
		self->build_pos = position;
		self->build_pos_x = self->build_pos % self->build_size_x;
		self->build_pos_y = (self->build_pos / self->build_size_x) % self->build_size_y;
		self->build_pos_z =self->build_pos / self->build_size_xy;
	}

	void builder_read_schematic_blocks(Scope<obj_builder> self)
	{
		IntType numTimelines = 0;
		Buffer* buffer = FindBuffer(global::buffer_current);

		debug_timer_start();
		builder_start(self);

		// Schematic palette from VarType to raw C++ types
		Heap<IntType> paletteBlocks, paletteStateIds;
		Heap<BoolType> paletteWaterlogged;
		if (self->sch_palette_blocks.IsArray())
		{
			IntType size = self->sch_palette_blocks.Arr().Size();
			paletteBlocks.Alloc(size);
			paletteStateIds.Alloc(size);
			paletteWaterlogged.Alloc(size);
			for (IntType i = 0; i < size; i++)
			{
				paletteBlocks[i] = self->sch_palette_blocks[i];
				paletteStateIds[i] = self->sch_palette_stateids[i];
				paletteWaterlogged[i] = self->sch_palette_waterlogged[i];
			}
		}

		IntType blockDataArray = self->sch_blockdata_array;
		IntType legacyBlockArray = self->sch_legacy_blocksarray;
		IntType legacyDataArray = self->sch_legacy_dataarray;

		// Populate sections with schematic data
		#pragma OPENMP_FOR reduction(+:numTimelines)
		for (IntType s = 0; s < Builder::sections.Size(); s++)
		{
			Section* section = Builder::sections[s];

			IntType b = 0;
			for (IntType sz = 0; sz < section->builder.size.z; sz++)
			for (IntType sy = 0; sy < section->builder.size.y; sy++)
			for (IntType sx = 0; sx < section->builder.size.x; sx++, b++)
			{
				// Get block position
				IntType bx = section->builder.pos.x + sx;
				IntType by = section->builder.pos.y + sy;
				IntType bz = section->builder.pos.z + sz;
				IntType bufferPos = bz * self->build_size_xy + by * self->build_size_x + bx;

				obj_block* block = nullptr;
				BuilderState state;

				if (!self->builder_scenery_legacy)
				{
					// Parse index
					IntType paletteIndex;
					if (self->sch_blockdata_ints) // Big endian indices
					{
						IntType off = blockDataArray + (bufferPos << 2); // array + pos * 4
						uint8_t b1 = buffer->data[off];
						uint8_t b2 = buffer->data[off + 1];
						uint8_t b3 = buffer->data[off + 2];
						uint8_t b4 = buffer->data[off + 3];
						paletteIndex = (b1 << 24) + (b2 << 16) + (b3 << 8) + b4;
					}
					else // uchar indices
						paletteIndex = buffer->data[blockDataArray + bufferPos];

					// Get block from instance id in schematic palette
					if (paletteIndex > 0)
					{
						block = ObjTypeOpt(obj_block, paletteBlocks[paletteIndex]);
						state.stateId = paletteStateIds[paletteIndex];
						state.waterlogged = paletteWaterlogged[paletteIndex];
					}
				}
				else
				{
					// Get block from legacy id+data
					uint8_t legacyId = buffer->data[legacyBlockArray + bufferPos];
					if (legacyId > 0 && global::legacy_block_set[legacyId])
					{
						uint8_t legacyData = buffer->data[legacyDataArray + bufferPos] % 16;
						block = ObjTypeOpt(obj_block, global::legacy_block_obj[legacyId][legacyData]);
						state.stateId = global::legacy_block_state_id[legacyId][legacyData].ToInt();
					}
				}

				if (block)
				{
					state.blockId = block->block_id;
					if (block->timeline)
						numTimelines++;
				}

				section->builder.paletteIndices[b] = section->AddBuilderState(state);
			}

			section->builder.palette.Trim();
		}

		self->sch_timeline_amount = numTimelines;
		debug_timer_stop("Parse blocks");
	}

	void builder_read_blocks_file(Scope<obj_builder> self)
	{
		IntType numTimelines = 0;
		Buffer* buffer = FindBuffer(global::buffer_current);

		debug_timer_start();

		self->file_map = buffer_read_string_short_be();
		self->build_size_y = buffer_read_short_be(); // Derp
		self->build_size_x = buffer_read_short_be();
		self->build_size_z = buffer_read_short_be();
		IntType blockData = buffer->pos;

		builder_start(self);

		// Populate sections with legacy blocks
		#pragma OPENMP_FOR reduction(+:numTimelines)
		for (IntType s = 0; s < Builder::sections.Size(); s++)
		{
			Section* section = Builder::sections[s];

			IntType b = 0;
			for (IntType sz = 0; sz < section->builder.size.z; sz++)
			for (IntType sy = 0; sy < section->builder.size.y; sy++)
			for (IntType sx = 0; sx < section->builder.size.x; sx++, b++)
			{
				// Get block position
				IntType bx = section->builder.pos.x + sx;
				IntType by = section->builder.pos.y + sy;
				IntType bz = section->builder.pos.z + sz;
				IntType bufferPos = bz * self->build_size_xy + by * self->build_size_x + bx;
				obj_block* block = nullptr;
				BuilderState state;

				// Get block from legacy id+data
				IntType off = blockData + bufferPos * 2;
				uint8_t legacyId = CAST_BITS(uint8_t, buffer->data[off]);
				uint8_t legacyData = CAST_BITS(uint8_t, buffer->data[off + 1]) & 15;
				if (legacyId > 0)
				{
					block = ObjTypeOpt(obj_block, global::legacy_block_obj[legacyId][legacyData]);
					state.stateId = global::legacy_block_state_id[legacyId][legacyData].ToInt();
				}

				if (block)
				{
					state.blockId = block->block_id;
					if (block->timeline)
						numTimelines++;
				}

				section->builder.paletteIndices[b] = section->AddBuilderState(state);
			}

			section->builder.palette.Trim();
		}

		self->sch_timeline_amount = numTimelines;
		debug_timer_stop("Loaded .blocks");
	}

	void builder_done(Scope<obj_builder> self)
	{
		for (IntType s = 0; s < Builder::sections.Size(); s++)
			delete Builder::sections[s];
		Builder::sections.FreeData();
		Builder::offset = { 0, 0, 0 };
		self->build_multithreaded = null_;
	}

	void builder_set_state_id(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z, IntType val)
	{
		WorldVec pos = { x, y, z };
		Builder::GetSection(pos)->GetBuilderState(pos).stateId = val;
	}

	void builder_set_render_model(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z, IntType val)
	{
		WorldVec pos = { x, y, z };
		Builder::GetSection(pos)->GetRenderModel(pos) = val;
	}

	IntType builder_add_render_model_multi_part(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z, ArrType arr)
	{
		WorldVec worldPos = { x, y, z };
		Section* section = Builder::GetSection(worldPos);
		IntType size = section->builder.renderModelMultipartIds.Size();

		IntType index;
		for (index = size - 1; index >= 1; index--)
			if (section->builder.renderModelMultipartIds.Value(index) == arr)
				break;
		
		if (index == 0)
		{
			index = size;
			section->builder.renderModelMultipartIds.Append(arr);
		}

		section->GetRenderModel(worldPos) = -index; // Negative number to use multipart list
		return 0;
	}

	IntType builder_get_block(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z)
	{
		WorldVec worldPos = { x, y, z };
		obj_block* block = Builder::blocks[Builder::GetSection(worldPos)->GetBuilderState(worldPos).blockId];
		return (block ? block->id : null_);
	}

	IntType builder_get_state_id(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z)
	{
		WorldVec worldPos = { x, y, z };
		return Builder::GetSection(worldPos)->GetBuilderState(worldPos).stateId;
	}

	IntType builder_get_waterlogged(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z)
	{
		WorldVec worldPos = { x, y, z };
		return Builder::GetSection(worldPos)->GetBuilderState(worldPos).waterlogged;
	}

	IntType builder_get_render_model_index(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z)
	{
		WorldVec worldPos = { x, y, z };
		return Builder::GetSection(worldPos)->GetRenderModel(worldPos);
	}

	IntType builder_get_render_model(Scope<obj_builder_thread> self, IntType x, IntType y, IntType z)
	{
		IntType index = builder_get_render_model_index(self, x, y, z);
		if (index <= 0)
			return null_;

		return Builder::renderModels[index]->id;
	}

	ArrType builder_get_render_model_multipart(IntType x, IntType y, IntType z, IntType index)
	{
		return Builder::GetSection({ x, y, z })->builder.renderModelMultipartIds.Value(index);
	}

	IntType block_get_render_model(VarType object, RealType emissive, BoolType offset, BoolType offsetXY)
	{
		const ArrType& models = idVar(object, model).Arr();
		obj_block_render_model* model = nullptr;
		BoolType randBlocks = idVar(global::mc_builder, build_randomize);

		if (models.Size() > 1 && randBlocks)
		{
			// Pick a random model from the list
			IntType totalWeight = idVar(object, total_weight).ToInt();
			IntType rand = irandom(totalWeight - 1) + 1;
			for (IntType m = 0; m < models.Size(); m++)
			{
				model = ObjType(obj_block_render_model, models.Value(m));
				rand -= model->weight;
				if (rand <= 0)
					break;
			}
		}
		else if (models.Size() > 0 || randBlocks) // Pick first
			model = ObjType(obj_block_render_model, models.Value(0));

		if (model)
		{
			model->emissive = emissive;
			model->random_offset = offset;
			model->random_offset_xy = offsetXY;
			return model->rendermodel_id;
		}

		return 0;
	}

	Vertex builder_create_vertex(Scope<obj_builder_thread> self, RealType x, RealType y, RealType z, RealType tx, RealType ty, RealType nx, RealType ny, RealType nz)
	{
		BoolType wavexy, wavez;
		wavexy = false;
		wavez = false;

		// Wave setting
		if (self->block_vertex_wave != e_vertex_wave_NONE)
		{
			// Vertex Z must be within zmin and zmax (if set)
			if ((self->block_vertex_wave_zmin == null_ || z > self->block_vertex_wave_zmin) &&
				(self->block_vertex_wave_zmax == null_ || z < self->block_vertex_wave_zmax))
			{
				if (self->block_vertex_wave == e_vertex_wave_ALL)
				{
					wavexy = true;
					wavez = true;
				}
				else if (self->block_vertex_wave == e_vertex_wave_Z_ONLY)
					wavez = true;
			}
		}

		return Vertex{
			x, y, z,
			nx, ny, nz,
			self->block_vertex_rgb, self->block_vertex_alpha,
			tx, ty,
			wavexy, wavez, self->block_vertex_emissive, self->block_vertex_subsurface
		};
	}

	// Returns the OptiFine-style culled-face mask for a leaf cube in the current builder, or -1 when ineligible.
	IntType builder_get_smart_leaf_faces(IntType builderThreadId, IntType modelId)
	{
		const app* application = global::_app;
		if (!application->project_render_smart_leaves.ToBool() || application->project_render_opaque_leaves.ToBool())
		{
			return -1;
		}
		const obj_builder_thread* thread = ObjTypeOpt(obj_builder_thread, builderThreadId);
		if (!thread)
		{
			return -1;
		}
		const obj_block* block = ObjTypeOpt(obj_block, thread->block_current);
		if (!block || block->type != "leaves")
		{
			return -1;
		}
		const obj_block_render_model* model = ObjType(obj_block_render_model, modelId);
		if (model->element_amount != 1)
		{
			return -1;
		}
		const obj_block_render_element* element = ObjType(obj_block_render_element, model->element.Value(0));
		bool isFullCube = !element->rotated && element->from_x == 0.0 && element->from_y == 0.0 && element->from_z == 0.0 &&
			element->to_x == block_size_ && element->to_y == block_size_ && element->to_z == block_size_;
		bool hasSixFaces = element->face_render_xp.ToBool() && element->face_render_xn.ToBool() &&
			element->face_render_yp.ToBool() && element->face_render_yn.ToBool() &&
			element->face_render_zp.ToBool() && element->face_render_zn.ToBool();
		if (!isFullCube || !hasSixFaces)
		{
			return -1;
		}
		const WorldVec position(thread->build_pos_x, thread->build_pos_y, thread->build_pos_z);
		const WorldVec offsets[e_dir_amount] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
		IntType culledFaces = 0;
		for (IntType direction = 0; direction < e_dir_amount; direction++)
		{
			WorldVec adjacent = position + offsets[direction];
			if (adjacent.x < 0 || adjacent.y < 0 || adjacent.z < 0 ||
				adjacent.x >= thread->build_size_x || adjacent.y >= thread->build_size_y || adjacent.z >= thread->build_size_z)
			{
				continue;
			}
			const BuilderState& neighbor = Builder::GetSection(adjacent)->GetBuilderState(adjacent);
			// Mine-imator groups all leaf species in one block object and stores the species as its state ID.
			if (neighbor.blockId == block->block_id && neighbor.stateId == thread->block_state_id_current)
			{
				culledFaces |= IntType(1) << direction;
			}
		}
		return culledFaces;
	}

#if defined(MINEIMATOR_SHADER_PACK_DIAGNOSTICS)
	// Generates a leaf against matching and different neighbors and verifies both leaf modes' index counts.
	bool Builder::CheckSmartLeaves(QString& error)
	{
		obj_block* leaves = mcBlockIdObjMap.value("oak_leaves");
		if (!leaves || sections.Size() != 0)
		{
			error = "Smart Leaves requires loaded Minecraft assets and an idle scenery builder.";
			return false;
		}
		app* application = global::_app;
		obj_builder* builder = ObjType(obj_builder, global::mc_builder);
		VarType originalSmartLeaves = application->project_render_smart_leaves;
		VarType originalOpaqueLeaves = application->project_render_opaque_leaves;
		ArrType originalBuffers = builder->vbuffer;
		WorldVec originalOffset = offset;
		auto restore = qScopeGuard([&]
		{
			application->project_render_smart_leaves = originalSmartLeaves;
			application->project_render_opaque_leaves = originalOpaqueLeaves;
			builder->vbuffer = originalBuffers;
			sections.FreeData();
			offset = originalOffset;
		});
		application->project_render_opaque_leaves = false;
		application->project_render_smart_leaves = true;
		offset = {0, 0, 0};
		Section fixture({0, 0, 0}, {2, 1, 2});
		sections.Alloc(1);
		sections[0] = &fixture;
		uint16_t oak = static_cast<uint16_t>(leaves->default_state_id);
		uint16_t otherSpecies = (oak + 1) % static_cast<int>(leaves->state_id_amount);
		uint16_t blockId = static_cast<uint16_t>(leaves->block_id);
		fixture.builder.paletteIndices[0] = fixture.AddBuilderState({blockId, oak, false});
		fixture.builder.paletteIndices[1] = fixture.AddBuilderState({blockId, oak, true});
		fixture.builder.paletteIndices[2] = fixture.AddBuilderState({blockId, otherSpecies, false});
		obj_builder_thread thread;
		thread.threadid = 0;
		thread.build_size_x = 2;
		thread.build_size_y = 2;
		thread.build_size_z = 1;
		thread.block_current = leaves->id;
		thread.block_state_id_current = oak;
		Scope<obj_builder_thread> scope(&thread);
		IntType modelIndex = block_set_leaves(scope);
		IntType modelId = renderModels[modelIndex]->id;
		// Runs the actual GML generator against the fixture and counts completed native indices.
		auto countIndices = [&](bool useSmartLeaves)
		{
			application->project_render_smart_leaves = useSmartLeaves;
			VertexBuffer buffer;
			builder->vbuffer = ArrType();
			for (IntType depth = 0; depth < e_block_depth_amount; depth++)
			{
				for (IntType layer = 0; layer < e_block_vbuffer_amount; layer++)
				{
					builder->vbuffer[depth][layer] = buffer.id;
				}
			}
			block_render_model_generate(scope, modelId);
			buffer.Complete();
			if (useSmartLeaves)
			{
				if (buffer.ConnectedFaces().size() != 5)
				{
					error = "Smart Leaves did not preserve the five visible CTM faces.";
					return IntType(-1);
				}
				const auto& face = buffer.ConnectedFaces().first();
				bool hasMatchingSpecies = face.IsConnected(ConnectedTextureRules::Connect::Block, {1, 0, 0});
				bool hasDifferentSpecies = face.IsConnected(ConnectedTextureRules::Connect::Block, {0, 0, 1});
				bool hasDifferentWaterState = face.IsConnected(ConnectedTextureRules::Connect::State, {1, 0, 0});
				if (!hasMatchingSpecies || hasDifferentSpecies || hasDifferentWaterState)
				{
					error = "CTM leaf connections confused species, native block objects, or waterlogged state.";
					return IntType(-1);
				}
			}
			return buffer.numIndices;
		};
		IntType smartIndices = countIndices(true);
		IntType ordinaryIndices = countIndices(false);
		if (smartIndices < 0 || ordinaryIndices < 0)
		{
			return false;
		}
		if (smartIndices != 5 * 12 || ordinaryIndices != 6 * 6)
		{
			error = "Smart Leaves generated unexpected scenery indices: " + QString::number(smartIndices) +
				" with Smart Leaves and " + QString::number(ordinaryIndices) + " with ordinary leaves.";
			return false;
		}
		return true;
	}
#endif

	// Appends the supplied water heights to the scenery buffer's thread-local metadata.
	void builder_add_water_cell(IntType bufferId, IntType threadId, IntType blockX, IntType blockY, IntType blockZ,
		RealType northwest, RealType northeast, RealType southeast, RealType southwest)
	{
		VertexBuffer* buffer = FindVertexBuffer(bufferId);
		if (buffer)
		{
			VertexBuffer::WaterCell cell;
			cell.block = {static_cast<qint32>(blockX), static_cast<qint32>(blockY), static_cast<qint32>(blockZ)};
			cell.heights = {static_cast<float>(northwest), static_cast<float>(northeast),
				static_cast<float>(southeast), static_cast<float>(southwest)};
			buffer->AddWaterCell(cell, threadId);
		}
	}

	// Adds a transformed, textured quad to the active builder buffer, with an optional reverse winding.
	void builder_add_face(Scope<obj_builder_thread> self,
		RealType x1, RealType y1, RealType z1,
		RealType x2, RealType y2, RealType z2,
		RealType x3, RealType y3, RealType z3,
		RealType x4, RealType y4, RealType z4,
		RealType tx1, RealType ty1,
		RealType tx2, RealType ty2,
		RealType tx3, RealType ty3,
		RealType tx4, RealType ty4,
		VarType transform, BoolType renderBackFace, IntType direction)
	{
		// Apply matrix
		if (transform.IsMatrix())
		{
			const Matrix& mat = transform.Mat().matrix;
			VecType p1 = mat * VecType(x1, y1, z1, 1);
			VecType p2 = mat * VecType(x2, y2, z2, 1);
			VecType p3 = mat * VecType(x3, y3, z3, 1);
			VecType p4 = mat * VecType(x4, y4, z4, 1);
			x1 = p1.x, y1 = p1.y, z1 = p1.z;
			x2 = p2.x, y2 = p2.y, z2 = p2.z;
			x3 = p3.x, y3 = p3.y, z3 = p3.z;
			x4 = p4.x, y4 = p4.y, z4 = p4.z;
		}

		// Calculate normal
		RealType nx = (z1 - z2) * (y3 - y2) - (y1 - y2) * (z3 - z2);
		RealType ny = (x1 - x2) * (z3 - z2) - (z1 - z2) * (x3 - x2);
		RealType nz = (y1 - y2) * (x3 - x2) - (x1 - x2) * (y3 - y2);

		std::array<Vertex, 4> vertices = {
			builder_create_vertex(self, x1, y1, z1, tx1, ty1, nx, ny, nz),
			builder_create_vertex(self, x2, y2, z2, tx2, ty2, nx, ny, nz),
			builder_create_vertex(self, x3, y3, z3, tx3, ty3, nx, ny, nz),
			builder_create_vertex(self, x4, y4, z4, tx4, ty4, nx, ny, nz)
		};
		ConnectedTextureFace connectedFace;
		bool hasConnectedFace = Builder::CaptureConnectedFace(*self.object, direction, vertices, connectedFace);
		FindVertexBuffer(self->block_vbuffer_current)->AddFace(vertices[0], vertices[1], vertices[2], vertices[3],
			self->threadid, renderBackFace, hasConnectedFace ? &connectedFace : nullptr);
	}

	void builder_add_triangle(Scope<obj_builder_thread> self,
		RealType x1, RealType y1, RealType z1,
		RealType x2, RealType y2, RealType z2,
		RealType x3, RealType y3, RealType z3,
		RealType tx1, RealType ty1,
		RealType tx2, RealType ty2,
		RealType tx3, RealType ty3,
		VarType transform)
	{
		// Apply matrix
		if (transform.IsMatrix())
		{
			const Matrix& mat = transform.Mat().matrix;
			VecType p1 = mat * VecType(x1, y1, z1, 1);
			VecType p2 = mat * VecType(x2, y2, z2, 1);
			VecType p3 = mat * VecType(x3, y3, z3, 1);
			x1 = p1.x, y1 = p1.y, z1 = p1.z;
			x2 = p2.x, y2 = p2.y, z2 = p2.z;
			x3 = p3.x, y3 = p3.y, z3 = p3.z;
		}

		// Calculate normal
		RealType nx = (z1 - z2) * (y3 - y2) - (y1 - y2) * (z3 - z2);
		RealType ny = (x1 - x2) * (z3 - z2) - (z1 - z2) * (x3 - x2);
		RealType nz = (y1 - y2) * (x3 - x2) - (x1 - x2) * (y3 - y2);

		// Add triangle
		FindVertexBuffer(self->block_vbuffer_current)->AddTriangle(
			builder_create_vertex(self, x1, y1, z1, tx1, ty1, nx, ny, nz),
			builder_create_vertex(self, x2, y2, z2, tx2, ty2, nx, ny, nz),
			builder_create_vertex(self, x3, y3, z3, tx3, ty3, nx, ny, nz),
			self->threadid
		);
	}

	BoolType res_load_scenery_world(Scope<obj_resource> self)
	{
		// Sections already generated
		if (Builder::sections.Size())
			return true;

		if (!QDir(self->world_regions_dir.Str()).exists())
			return false;

		World::Open((QString)self->world_regions_dir.Str());
		if (!World::regions.count())
		{
			World::Close();
			return false;
		}

		// Get box
		VecType boxStart = self->world_box_start;
		VecType boxEnd = self->world_box_end;
		if ((boxEnd - boxStart).GetLength() < 2)
		{
			World::Close();
			return false;
		}

		WorldBox box(WorldVec(boxStart.x, boxStart.y, boxStart.z), WorldVec(boxEnd.x, boxEnd.y, boxEnd.z));

		// Apply resource filters
		List& filterList = DsList(global::_app->setting_world_import_filter_list);
		BoolType oldFilterEnabled = global::_app->setting_world_import_filter_enabled;
		IntType oldFilterMode = global::_app->setting_world_import_filter_mode;
		auto oldFilterList = filterList.vec;

		global::_app->setting_world_import_filter_enabled = self->world_filter_array.Size() > 0;
		filterList.vec.clear();
		for (IntType i = 0; i < self->world_filter_array.Size(); i++)
			filterList.vec.append({ self->world_filter_array.Value(i), 0 });
		
		World::ApplyFilter();

		// Generate sections for scenery builder
		World::GenerateBuilderSections(box);

		// Restore settings
		global::_app->setting_world_import_filter_enabled = oldFilterEnabled;
		global::_app->setting_world_import_filter_mode = oldFilterMode;
		filterList.vec = oldFilterList;
		World::ApplyFilter();
		World::Close();

		return true;
	}

	// Returns the current effective leaf mode recorded in a scenery mesh cache header.
	static uchar GetLeafCacheMode()
	{
		if (global::_app->project_render_opaque_leaves.ToBool())
		{
			return 1;
		}
		return global::_app->project_render_smart_leaves.ToBool() ? 2 : 0;
	}

	// Serializes the resource's scenery buffers and leaf mode to the specified cache file.
	void res_save_block_cache(Scope<obj_resource> self, StringType filename)
	{
	#if !BLOCK_MESH_CACHE_ENABLED
		return;
	#endif
		// Find required size
		obj_resource* res = self.object;
		IntType totalBytes = 0;
		RealType approxGzipRatio = 0.14;
		for (IntType d = 0; d < e_block_depth_amount; d++)
		for (IntType vb = 0; vb < e_block_vbuffer_amount; vb++)
			totalBytes += FindVertexBuffer(res->block_vbuffer.Value(d).Value(vb))->GetWriteBytes();
		IntType mb = ceil((totalBytes / 1000000.0) * approxGzipRatio);

		if (mb > 50)
		{
			if (!question(text_get({ "loadscenerysavecache", string(mb) + StringType("MB") })))
			{
				// CPU data of meshes won't be needed
				for (IntType d = 0; d < e_block_depth_amount; d++)
				for (IntType vb = 0; vb < e_block_vbuffer_amount; vb++)
					if (VertexBuffer* buf = FindVertexBuffer(res->block_vbuffer.Value(d).Value(vb)))
						for (Mesh<>* mesh : buf->meshes)
						{
							if (!buf->ConnectedFaces().isEmpty())
							{
								continue;
							}
							mesh->vertexData.FreeData();
							mesh->indexData.FreeData();
						}
				return;
			}
		}

		Timer tmr;
		QByteArray data;
		QDataStream out(&data, QIODevice::WriteOnly);

		// Save format
		uchar format = BLOCK_MESH_CACHE_FORMAT;
		out << format;
		out << GetLeafCacheMode();

		// Save size
		out << (qint64)res->scenery_size.x;
		out << (qint64)res->scenery_size.y;
		out << (qint64)res->scenery_size.z;

		// Write vertex buffers
		for (IntType d = 0; d < e_block_depth_amount; d++)
		for (IntType vb = 0; vb < e_block_vbuffer_amount; vb++)
			FindVertexBuffer(res->block_vbuffer.Value(d).Value(vb))->Write(out);
		IntType waterBufferId = res->block_vbuffer.Value(e_block_depth_DEPTH2).Value(e_block_vbuffer_WATER);
		FindVertexBuffer(waterBufferId)->WriteWaterCells(out);
		for (IntType depth = 0; depth < e_block_depth_amount; depth++)
		{
			for (IntType layer = 0; layer < e_block_vbuffer_amount; layer++)
			{
				FindVertexBuffer(res->block_vbuffer.Value(depth).Value(layer))->WriteConnectedFaces(out);
			}
		}

		tmr.Print("Write block mesh cache");

		// Compress on a new thread
		QThread* thread;
		QString outName = filename.QStr();
		QString tempName = (QString)gmlGlobal::game_save_id + QFileInfo(filename).fileName();
		thread = QThread::create([outName, tempName, data]
		{
			Timer tmr;
			QFile outFile(outName);
			QFile tempFile(tempName);
			AddPerms(tempFile);
			Gzip::Compress(data, tempName);
			AddPerms(outFile);
			outFile.remove();
			tempFile.copy(outName);
			tempFile.remove();
			tmr.Print("Compress block mesh cache");
		});
		thread->start();
	}

	// Loads the requested scenery cache only if its format and leaf mode match this project.
	BoolType res_load_block_cache(Scope<obj_resource> self, StringType filename)
	{
	#if !BLOCK_MESH_CACHE_ENABLED
		return false;
	#endif
		Timer tmr;
		QByteArray data;
		Gzip::Decompress(filename, data);
		tmr.Print("Unzip block mesh cache");
		tmr.Reset();
		QDataStream in(&data, QIODevice::ReadOnly);

		// Check format
		uchar format = 0;
		in >> format;
		// Rebuild older caches once when their source is available, so changing packs also works in existing projects.
		QString sourcePath = filename.QStr();
		if (sourcePath.endsWith(".meshcache"))
		{
			sourcePath.chop(10);
		}
		if (format < BLOCK_MESH_CACHE_FORMAT && QFileInfo(sourcePath).isFile())
		{
			return false;
		}
		if (format == 3 || format == 4 || format == 5 || format == 6 || format == BLOCK_MESH_CACHE_FORMAT)
		{
			uchar leafMode = 0;
			in >> leafMode;
			if (in.status() != QDataStream::Ok || leafMode != GetLeafCacheMode())
			{
				return false;
			}
		}
		else if (format != 2 || GetLeafCacheMode() == 2)
		{
			// Version 2 has no leaf mode. Preserve its existing use with legacy leaf settings.
			return false;
		}

		// Load size
		qint64 sizeX, sizeY, sizeZ;
		in >> sizeX;
		in >> sizeY;
		in >> sizeZ;
		self->scenery_size = { (RealType)sizeX, (RealType)sizeY, (RealType)sizeZ };

		// Stage the buffers until the trailing water data has been read successfully.
		std::array<std::unique_ptr<VertexBuffer>, e_block_depth_amount * e_block_vbuffer_amount> buffers;
		for (auto& buffer : buffers)
		{
			buffer = std::make_unique<VertexBuffer>(in, format >= 5);
			if (in.status() != QDataStream::Ok)
			{
				return false;
			}
		}
		const IntType waterBufferIndex = e_block_depth_DEPTH2 * e_block_vbuffer_amount + e_block_vbuffer_WATER;
		if (format >= 4 && !buffers[waterBufferIndex]->ReadWaterCells(in))
		{
			return false;
		}
		if (format >= 5)
		{
			for (auto& buffer : buffers)
			{
				if (!buffer->ReadConnectedFaces(in, format))
				{
					return false;
				}
			}
		}
		for (IntType depth = 0; depth < e_block_depth_amount; depth++)
		{
			for (IntType layer = 0; layer < e_block_vbuffer_amount; layer++)
			{
				IntType bufferIndex = depth * e_block_vbuffer_amount + layer;
				vertex_delete_buffer(self->block_vbuffer[depth][layer]);
				self->block_vbuffer[depth][layer] = buffers[bufferIndex].release()->id;
			}
		}

		tmr.Print("Read block mesh cache");
		return true;
	}
}
