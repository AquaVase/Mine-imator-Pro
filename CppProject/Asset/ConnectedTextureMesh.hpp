#pragma once

#include "ConnectedTextureRules.hpp"
#include <QDataStream>

namespace CppProject
{
	// Retains pack-independent connectivity and the original quad's location in a completed native mesh.
	struct ConnectedTextureFace
	{
		ConnectedTextureRules::Position position = {0, 0, 0};
		quint32 meshIndex = 0;
		quint32 firstVertex = 0;
		quint32 matchingBlocks = 0;
		quint32 matchingStates = 0;
		quint32 matchingTiles = 0;
		quint16 textureSlot = 0;
		quint8 face = 0;
		quint8 axis = 0;
		ConnectedTextureRules::BlockState blockState;
		std::optional<qint64> linkedHeight;

		// Tests a relative Minecraft offset against the requested connection mode's captured neighborhood.
		bool IsConnected(ConnectedTextureRules::Connect mode, const ConnectedTextureRules::Position& offset) const;
		// Writes explicit fields in a portable order; no structure padding or host byte order is serialized.
		void Write(QDataStream& stream) const;
		// Returns the exact portable byte size, including UTF-8 property strings.
		qint64 GetWriteBytes() const;
		// Reads the same fields and rejects invalid directions, texture slots, and neighborhood masks.
		bool Read(QDataStream& stream, int cacheFormat = 7);
	};
}
