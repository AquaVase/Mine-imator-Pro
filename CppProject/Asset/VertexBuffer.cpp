#include "VertexBuffer.hpp"
#include "Shader.hpp"
#include "Type/VecType.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <QSet>

namespace CppProject
{
	VertexBuffer::VertexBuffer(QDataStream& stream, bool keepCpuData) : VertexBuffer()
	{
		qint64 numMeshes;
		stream >> numMeshes;

		for (IntType m = 0; m < numMeshes; m++)
		{
			qint64 numVert, numInd;
			stream >> numVert;
			stream >> numInd;

			if (!numInd)
				break;

			Mesh<>* mesh = new Mesh;
			mesh->numVertices = numVert;
			mesh->numIndices = numInd;

			// Read vertices
			mesh->vertexData.Alloc(mesh->numVertices);
			if (stream.readRawData((char*)mesh->vertexData.data, (int)mesh->numVertices * sizeof(Vertex)) <= 0)
				WARNING("readRawData error");

			// Read indices
			mesh->indexData.Alloc(mesh->numIndices);
			if (stream.readRawData((char*)mesh->indexData.data, (int)mesh->numIndices * sizeof(uint32_t)) <= 0)
				WARNING("readRawData error");

			// Create mesh buffers
			mesh->bounds = Bounds(mesh->vertexData);
			mesh->CreateBuffers(numIndices > MAX_BATCH_INDICES && !keepCpuData);
			meshes.append(mesh);
			numIndices += numInd;
		}
	}

	IntType VertexBuffer::Submit(Shader* shader, Matrix boundsTransform)
	{
		IntType calls = 0;
		for (Mesh<>* mesh : meshes)
		{
			Bounds worldBounds;
			worldBounds.AddBounds(mesh->bounds, boundsTransform);

			if (GFX->IsVisible(worldBounds))
			{
				mesh->BeginUse();
				shader->SubmitVertices(Shader::TRIANGLE_LIST, mesh->numIndices);
				mesh->EndUse();
				calls++;
			}
			else
				shader->ResetObjects();
		}

		return calls;
	}

	VertexBuffer::~VertexBuffer()
	{
		for (Mesh<>* mesh : meshes)
			delete mesh;
	}

	Vertex& VertexBuffer::GetCurrentVertex(IntType elementIndex, IntType threadId)
	{
		ThreadData& thread = threads[threadId];

		// Begin new vertex
		if (thread.elemAdded[elementIndex])
		{
			for (IntType el = 0; el < 5; el++)
				thread.elemAdded[el] = false;

			AddVertex(thread.currentVertex, threadId);
			thread.currentVertex = Vertex();
		}
		
		thread.elemAdded[elementIndex] = true;
		return thread.currentVertex;
	}

	void VertexBuffer::AddVertex(const Vertex& vertex, IntType threadId)
	{
		ThreadData& thread = threads[threadId];

		// Find mesh
		ThreadData::MeshData* mesh;
		if (thread.meshes.size())
			mesh = thread.meshes.last();
		else
			thread.meshes.append(mesh = new ThreadData::MeshData);

		// Allocate data
		if (!mesh->indices.Size())
		{
			mesh->indices.Alloc(1024);
			mesh->vertices.Alloc(1024);
		}

		// Check if already added in current face
		IntType i = 0;
		for (IntType v = mesh->vertices.Size() - 1; v >= 0; v--)
		{
			if (i++ > 6)
				break;

			if (mesh->vertices.Value(v) == vertex)
			{
				mesh->indices.Append(v);
				return;
			}
		}

		mesh->indices.Append(mesh->vertices.Size());
		mesh->vertices.Append(vertex);
	}

	void VertexBuffer::AddTriangle(const Vertex& v1, const Vertex& v2, const Vertex& v3, IntType threadId)
	{
		ThreadData& thread = threads[threadId];

		// Find mesh
		ThreadData::MeshData* mesh;
		if (thread.meshes.size())
			mesh = thread.meshes.last();
		else
			thread.meshes.append(mesh = new ThreadData::MeshData);

		// Create new mesh
		if (mesh->indices.Size() + 3 > MAX_MESH_INDICES)
			thread.meshes.append(mesh = new ThreadData::MeshData);

		// Allocate data
		if (!mesh->indices.Size())
		{
			mesh->indices.Alloc(1024);
			mesh->vertices.Alloc(1024);
		}

		// Create triangle
		IntType vertOffset = mesh->vertices.Size();
		mesh->indices.Append(vertOffset + 0);
		mesh->indices.Append(vertOffset + 1);
		mesh->indices.Append(vertOffset + 2);
		mesh->vertices.Append(v1);
		mesh->vertices.Append(v2);
		mesh->vertices.Append(v3);
	}

	// Stores the four input vertices once, even when the quad renders from both sides.
	void VertexBuffer::AddFace(const Vertex& first, const Vertex& second, const Vertex& third, const Vertex& fourth,
		IntType threadId, bool renderBackFace, const ConnectedTextureFace* connectedFace)
	{
		ThreadData& thread = threads[threadId];

		// Find mesh
		ThreadData::MeshData* mesh;
		if (thread.meshes.size())
		{
			mesh = thread.meshes.last();
		}
		else
		{
			thread.meshes.append(mesh = new ThreadData::MeshData);
		}

		// Create new mesh
		IntType addedIndices = renderBackFace ? 12 : 6;
		if (mesh->indices.Size() + addedIndices > MAX_MESH_INDICES)
		{
			thread.meshes.append(mesh = new ThreadData::MeshData);
		}

		// Allocate data
		if (!mesh->indices.Size())
		{
			mesh->indices.Alloc(1024);
			mesh->vertices.Alloc(1024);
		}

		// Create face
		IntType vertOffset = mesh->vertices.Size();
		if (connectedFace)
		{
			ConnectedTextureFace record = *connectedFace;
			record.firstVertex = static_cast<quint32>(vertOffset);
			mesh->connectedFaces.append(record);
		}
		mesh->indices.Append(vertOffset + 0);
		mesh->indices.Append(vertOffset + 1);
		mesh->indices.Append(vertOffset + 2);
		mesh->indices.Append(vertOffset + 2);
		mesh->indices.Append(vertOffset + 3);
		mesh->indices.Append(vertOffset + 0);
		if (renderBackFace)
		{
			// Flip triangle winding while retaining the front face's texture coordinates and vertex normals.
			mesh->indices.Append(vertOffset + 2);
			mesh->indices.Append(vertOffset + 1);
			mesh->indices.Append(vertOffset + 0);
			mesh->indices.Append(vertOffset + 0);
			mesh->indices.Append(vertOffset + 3);
			mesh->indices.Append(vertOffset + 2);
		}
		mesh->vertices.Append(first);
		mesh->vertices.Append(second);
		mesh->vertices.Append(third);
		mesh->vertices.Append(fourth);
	}

	// Stores a fluid cell separately from visible triangles, including enclosed water blocks.
	void VertexBuffer::AddWaterCell(const WaterCell& cell, IntType threadId)
	{
		threads[threadId].waterCells.append(cell);
	}

	// Tests local coordinates against the same four-triangle surface used by the liquid builder.
	bool VertexBuffer::ContainsWater(const VecType& localPosition) const
	{
	if (!HasWaterCells())
		{
			return false;
		}
		const RealType blockSize = 16.0;
		const RealType coordinates[] = {localPosition.x / blockSize, localPosition.y / blockSize, localPosition.z / blockSize};
		std::array<qint32, 3> block;
		for (size_t axis = 0; axis < block.size(); axis++)
		{
			RealType index = std::floor(coordinates[axis]);
			if (!std::isfinite(index) || index < std::numeric_limits<qint32>::min() || index > std::numeric_limits<qint32>::max())
			{
				return false;
			}
			block[axis] = static_cast<qint32>(index);
		}
		// Cells are sorted lexicographically by block coordinate at completion and in the cache.
		auto found = std::lower_bound(waterCells.cbegin(), waterCells.cend(), block,
			[](const WaterCell& cell, const std::array<qint32, 3>& key) { return cell.block < key; });
		if (found == waterCells.cend() || found->block != block)
		{
			return false;
		}
		const auto& heights = found->heights;
		RealType center = (heights[0] + heights[1] + heights[2] + heights[3]) * 0.25;
		RealType offsetX = coordinates[0] - block[0] - 0.5;
		RealType offsetY = coordinates[1] - block[1] - 0.5;
		RealType distanceFromCenter = std::max(std::abs(offsetX), std::abs(offsetY)) * 2.0;
		RealType height = center;
		if (distanceFromCenter > 0.0)
		{
			// Project from the middle vertex to the perimeter of the triangle containing the eye.
			RealType edgeX = offsetX / distanceFromCenter + 0.5;
			RealType edgeY = offsetY / distanceFromCenter + 0.5;
			RealType edgeHeight = 0.0;
			if (std::abs(offsetX) > std::abs(offsetY))
			{
				int lower = offsetX < 0.0 ? 0 : 1;
				int upper = offsetX < 0.0 ? 3 : 2;
				edgeHeight = heights[lower] * (1.0 - edgeY) + heights[upper] * edgeY;
			}
			else
			{
				int left = offsetY < 0.0 ? 0 : 3;
				int right = offsetY < 0.0 ? 1 : 2;
				edgeHeight = heights[left] * (1.0 - edgeX) + heights[right] * edgeX;
			}
			height += (edgeHeight - center) * distanceFromCenter;
		}
		RealType heightAboveBottom = (coordinates[2] - block[2]) * blockSize;
		return heightAboveBottom < height;
	}

	// Serializes the sorted coordinates and exact floating-point surface heights.
	void VertexBuffer::WriteWaterCells(QDataStream& stream) const
	{
		stream << static_cast<quint32>(waterCells.size());
		for (const WaterCell& cell : waterCells)
		{
			for (qint32 coordinate : cell.block)
			{
				stream << coordinate;
			}
			for (float height : cell.heights)
			{
				stream << height;
			}
		}
	}

	// Loads sorted water cells, committing them only after the entire section has been validated.
	bool VertexBuffer::ReadWaterCells(QDataStream& stream)
	{
		quint32 cellCount = 0;
		stream >> cellCount;
		// In the scenery cache, QDataStream stores each height as a double regardless of its float input type.
		const qint64 cellBytes = 3 * sizeof(qint32) + 4 * sizeof(double);
		if (stream.status() != QDataStream::Ok || cellCount > stream.device()->bytesAvailable() / cellBytes)
		{
			return false;
		}
		QVector<WaterCell> loaded;
		loaded.reserve(cellCount);
		for (quint32 cellIndex = 0; cellIndex < cellCount; cellIndex++)
		{
			WaterCell cell;
			for (qint32& coordinate : cell.block)
			{
				stream >> coordinate;
			}
			for (float& height : cell.heights)
			{
				stream >> height;
				if (!std::isfinite(height) || height < 0.0f || height > 16.0f)
				{
					return false;
				}
			}
			if (stream.status() != QDataStream::Ok || (!loaded.isEmpty() && loaded.back().block > cell.block))
			{
				return false;
			}
			loaded.append(cell);
		}
		waterCells = std::move(loaded);
		return true;
	}

	// Writes face connectivity separately from native geometry so old cache layouts remain readable.
	void VertexBuffer::WriteConnectedFaces(QDataStream& stream) const
	{
		stream << static_cast<quint32>(connectedFaces.size());
		for (const ConnectedTextureFace& face : connectedFaces)
		{
			face.Write(stream);
		}
	}

	// Loads a bounded set of unique quads; a failed trailer cannot replace existing connectivity.
	bool VertexBuffer::ReadConnectedFaces(QDataStream& stream, int cacheFormat)
	{
		quint32 faceCount = 0;
		stream >> faceCount;
		qint64 faceBytes = 48;
		if (cacheFormat >= 6)
		{
			faceBytes += 8;
		}
		if (cacheFormat >= 7)
		{
			faceBytes += 9;
		}
		if (stream.status() != QDataStream::Ok || faceCount > stream.device()->bytesAvailable() / faceBytes ||
			faceCount > static_cast<quint64>(numIndices) / 6)
		{
			return false;
		}
		QVector<ConnectedTextureFace> loaded;
		loaded.reserve(static_cast<int>(faceCount));
		QSet<quint64> usedVertices;
		for (quint32 faceIndex = 0; faceIndex < faceCount; faceIndex++)
		{
			ConnectedTextureFace face;
			if (!face.Read(stream, cacheFormat) || face.meshIndex >= static_cast<quint32>(meshes.size()))
			{
				return false;
			}
			Mesh<>* mesh = meshes[static_cast<int>(face.meshIndex)];
			if (quint64(face.firstVertex) + 4 > static_cast<quint64>(mesh->numVertices))
			{
				return false;
			}
			for (quint32 corner = 0; corner < 4; corner++)
			{
				quint64 address = (quint64(face.meshIndex) << 32) | (face.firstVertex + corner);
				if (usedVertices.contains(address))
				{
					return false;
				}
				usedVertices.insert(address);
			}
			loaded.append(face);
		}
		connectedFaces = std::move(loaded);
		if (connectedFaces.isEmpty() && numIndices > MAX_BATCH_INDICES)
		{
			for (Mesh<>* mesh : meshes)
			{
				mesh->vertexData.FreeData();
				mesh->indexData.FreeData();
			}
		}
		return true;
	}

	// Combines builder thread data into GPU meshes and searchable water/texture metadata.
	void VertexBuffer::Complete()
	{
		if (meshes.size())
		{
			WARNING("Buffer already completed");
			return;
		}

		// Find thread mesh targets
		IntType numThreads = 0;
		for (IntType t = 0; t < OPENMP_MAX_THREADS; t++)
		{
			ThreadData& thread = threads[t];
			waterCells.append(thread.waterCells);
			thread.waterCells.clear();

			// Complete current vertex
			for (IntType el = 0; el < 5; el++)
			{
				if (thread.elemAdded[el])
				{
					AddVertex(thread.currentVertex, t);
					break;
				}
			}

			// Thread has data
			if (thread.meshes.size())
				numThreads = t + 1;

			for (ThreadData::MeshData* threadMesh : thread.meshes)
			{
				// Find existing mesh with free space
				for (Mesh<>* mesh : meshes)
				{
					if (mesh->numIndices + threadMesh->indices.Size() >= MAX_MESH_INDICES)
						continue;

					threadMesh->targetMesh = mesh;
					threadMesh->targetVertexOffset = mesh->numVertices;
					threadMesh->targetIndexOffset = mesh->numIndices;
					mesh->numVertices += threadMesh->vertices.Size();
					mesh->numIndices += threadMesh->indices.Size();
					break;
				}

				// Create new
				if (!threadMesh->targetMesh)
				{
					Mesh<>* mesh = threadMesh->targetMesh = new Mesh;
					mesh->numVertices = threadMesh->vertices.Size();
					mesh->numIndices = threadMesh->indices.Size();
					meshes.append(mesh);
				}
				// Resolve thread-local vertex offsets while this loop still runs on one thread.
				for (ConnectedTextureFace record : threadMesh->connectedFaces)
				{
					record.meshIndex = static_cast<quint32>(meshes.indexOf(threadMesh->targetMesh));
					record.firstVertex += static_cast<quint32>(threadMesh->targetVertexOffset);
					connectedFaces.append(record);
				}
			}
		}
		// Lexicographic ordering gives logarithmic containment checks for each camera and scenery object.
		std::sort(waterCells.begin(), waterCells.end(),
			[](const WaterCell& first, const WaterCell& second) { return first.block < second.block; });

		if (!meshes.size())
			return;

		// Allocate meshes
		for (Mesh<>* mesh : meshes)
		{
			mesh->vertexData.Alloc(mesh->numVertices);
			mesh->indexData.Alloc(mesh->numIndices);
			numIndices += mesh->numIndices;
		}

		auto processThread = [&](IntType t)
		{
			ThreadData& thread = threads[t];
			for (ThreadData::MeshData* threadMesh : thread.meshes)
			{
				Mesh<>* mesh = threadMesh->targetMesh;

				// Copy vertices
				memcpy(mesh->vertexData.data + threadMesh->targetVertexOffset,
					threadMesh->vertices.Data(),
					threadMesh->vertices.SizeInBytes());

				// Copy indices
				if (threadMesh->targetVertexOffset == 0)
					memcpy(mesh->indexData.data + threadMesh->targetIndexOffset,
						threadMesh->indices.Data(),
						threadMesh->indices.SizeInBytes());
				
				else
					for (IntType i = 0; i < threadMesh->indices.Size(); i++)
						mesh->indexData[threadMesh->targetIndexOffset + i] = threadMesh->indices.Value(i) + threadMesh->targetVertexOffset;

				// Explicitly free memory (also done on Heap<> destruction)
				threadMesh->vertices.Clear();
				threadMesh->indices.Clear();

				delete threadMesh;
			}
			thread.meshes.clear();
		};

		// Copy mesh data from thread(s)
		if (numThreads > 1)
		{
			#pragma OPENMP_FOR
			for (IntType t = 0; t < numThreads; t++)
				processThread(t);
		}
		else
			processThread(0);

		// Generate buffers for meshes
		for (Mesh<>* mesh : meshes)
		{
			// Calculate tangent vector for each triangle
			for (IntType i = 0; i < mesh->numIndices / 3; i++)
			{
				Vertex& v1 = mesh->vertexData[mesh->indexData.Value(i * 3)];
				Vertex& v2 = mesh->vertexData[mesh->indexData.Value(i * 3 + 1)];
				Vertex& v3 = mesh->vertexData[mesh->indexData.Value(i * 3 + 2)];
				VecType edge1 = { v2.x - v1.x, v2.y - v1.y, v2.z - v1.z };
				VecType edge2 = { v3.x - v1.x, v3.y - v1.y, v3.z - v1.z };
				VecType deltaUv1 = { v2.u - v1.u, v2.v - v1.v };
				VecType deltaUv2 = { v3.u - v1.u, v3.v - v1.v };
				RealType f = 1.0 / (deltaUv1.x * deltaUv2.y - deltaUv1.y * deltaUv2.x);
				VecType t = ((edge1 * deltaUv2.y - edge2 * deltaUv1.y) * f).GetNormalized();
				v1.SetTangent(t.x, t.y, t.z);
				v2.SetTangent(t.x, t.y, t.z);
				v3.SetTangent(t.x, t.y, t.z);
			}

			mesh->bounds = Bounds(mesh->vertexData);
			mesh->CreateBuffers(numIndices > MAX_BATCH_INDICES && !saveData && connectedFaces.isEmpty());
		}
	}

	void VertexBuffer::Write(QDataStream& stream)
	{
		stream << (qint64)meshes.size();

		for (Mesh<>* mesh : meshes)
		{
			stream << (qint64)mesh->numVertices;
			stream << (qint64)mesh->numIndices;

			if (mesh->numIndices > 0)
			{
				stream.writeRawData((const char*)mesh->vertexData.Data(), (int)mesh->numVertices * sizeof(Vertex));
				stream.writeRawData((const char*)mesh->indexData.Data(), (int)mesh->numIndices * sizeof(uint32_t));

				if (numIndices > MAX_BATCH_INDICES && connectedFaces.isEmpty())
				{
					mesh->vertexData.FreeData();
					mesh->indexData.FreeData();
				}
			}
		}
	}

	IntType VertexBuffer::GetWriteBytes() const
	{
		IntType bytes = 8; // 64 bits numMeshes
		for (Mesh<>* mesh : meshes)
			bytes +=
				8 + 8 + // 64 bits numVertices + 64 bit numIndices
				mesh->numVertices * sizeof(Vertex) +
				mesh->numIndices * sizeof(uint32_t);

		bytes += 4;
		for (const auto& face : connectedFaces)
		{
			bytes += face.GetWriteBytes();
		}
		return bytes;
	}
}
