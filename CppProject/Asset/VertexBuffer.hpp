#pragma once
#include "Asset.hpp"
#include "FastVector.hpp"
#include "Render/Mesh.hpp"
#include "ConnectedTextureMesh.hpp"

#include <QDataStream>
#include <array>
#include <memory>

#define MAX_MESH_INDICES 10000000
#define MAX_BATCH_OBJECTS 1024
#define MAX_BATCH_TRIANGLES 20000
#define MAX_BATCH_INDICES MAX_BATCH_TRIANGLES * 3

namespace CppProject
{
	struct Shader;
	struct ConnectedTextureDrawCache;

	// Thread-safe vertex buffer asset, huge buffers are split up into several meshes upon creation.
	struct VertexBuffer : Asset
	{
		VertexBuffer() : Asset(ID_VertexBuffer) {}
		// Loads native geometry, optionally retaining CPU vertices for CTM selection after a cache reload.
		VertexBuffer(QDataStream& stream, bool keepCpuData = false);
		~VertexBuffer();

		// Submit the vertex buffer to be rendered, returns the number of render calls made.
		IntType Submit(Shader* shader, Matrix boundsTransform);

		// Returns a new or existing vertex for editing an element with an index.
		Vertex& GetCurrentVertex(IntType elementIndex, IntType threadId = 0);

		// Adds a new complete vertex.
		void AddVertex(const Vertex& vertex, IntType threadId = 0);

		// Adds a triangle with 3 vertices and generates 3 indices.
		void AddTriangle(const Vertex& v1, const Vertex& v2, const Vertex& v3, IntType threadId = 0);

		// Appends a quad to the selected thread, optionally sharing its vertices with a reverse-wound quad.
		void AddFace(const Vertex& first, const Vertex& second, const Vertex& third, const Vertex& fourth,
			IntType threadId = 0, bool renderBackFace = false, const ConnectedTextureFace* connectedFace = nullptr);

		// Returns pack-independent face records addressing this buffer's completed mesh vertices.
		const QVector<ConnectedTextureFace>& ConnectedFaces() const { return connectedFaces; }
		// Writes connectivity after the cache's water cells, retaining CPU vertices for future resource changes.
		void WriteConnectedFaces(QDataStream& stream) const;
		// Loads validated connectivity, rejecting records that do not address a complete quad in this buffer.
		bool ReadConnectedFaces(QDataStream& stream, int cacheFormat = 7);

		// Allocates the meshes from the added vertices.
		void Complete();

		// Writes the vertex buffer data to the given stream.
		void Write(QDataStream& stream);

		// Returns the required size in bytes for writing to a stream.
		IntType GetWriteBytes() const;

		// Stores the four corner heights of one water block for camera containment checks.
		struct WaterCell
		{
			std::array<qint32, 3> block;
			std::array<float, 4> heights;
		};

		// Records a cell from the indicated builder thread before the buffer is completed.
		void AddWaterCell(const WaterCell& cell, IntType threadId);
		// Returns whether the completed buffer carries any water cells.
		bool HasWaterCells() const { return !waterCells.isEmpty(); }
		// Returns whether a local native-space point lies below a recorded water surface.
		bool ContainsWater(const VecType& localPosition) const;
		// Writes completed water cells after the scenery cache's vertex buffers.
		void WriteWaterCells(QDataStream& stream) const;
		// Reads cells from a cache stream, rejecting malformed or incomplete data.
		bool ReadWaterCells(QDataStream& stream);

		IntType numIndices = 0;
		QVector<Mesh<>*> meshes;
		BoolType saveData = false; // Whether to discard data on CPU-side if it can't be used for batches
		// One derived draw layout for the currently selected atlas triple; changing resources replaces it.
		std::shared_ptr<ConnectedTextureDrawCache> connectedDrawCache;

		struct ThreadData
		{
			struct MeshData
			{
				FastVector<Vertex> vertices;
				FastVector<uint32_t> indices;
				QVector<ConnectedTextureFace> connectedFaces;
				Mesh<>* targetMesh = nullptr;
				IntType targetVertexOffset = 0, targetIndexOffset = 0;
			};
			QVector<MeshData*> meshes;
			QVector<WaterCell> waterCells;
			Vertex currentVertex;
			BoolType elemAdded[5] = { false, false, false, false, false };
		} threads[OPENMP_MAX_THREADS];

	private:
		QVector<WaterCell> waterCells;
		QVector<ConnectedTextureFace> connectedFaces;
	};
}
