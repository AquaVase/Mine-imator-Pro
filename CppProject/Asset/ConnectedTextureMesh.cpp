#include "ConnectedTextureMesh.hpp"

namespace CppProject
{
	namespace
	{
		// Writes bounded-length UTF-8 text with an explicit length prefix for cache portability.
		void WriteText(QDataStream& stream, const QString& text)
		{
			QByteArray bytes = text.toUtf8();
			stream << static_cast<quint32>(bytes.size());
			stream.writeRawData(bytes.constData(), bytes.size());
		}

		// Rejects excessive/truncated/invalid UTF-8 before allocating a cache string.
		bool ReadText(QDataStream& stream, QString& text)
		{
			quint32 size = 0;
			stream >> size;
			if (stream.status() != QDataStream::Ok || size > 65535 || size > stream.device()->bytesAvailable())
			{
				return false;
			}
			QByteArray bytes(static_cast<int>(size), '\0');
			if (stream.readRawData(bytes.data(), bytes.size()) != bytes.size())
			{
				return false;
			}
			text = QString::fromUtf8(bytes);
			return text.toUtf8() == bytes;
		}
	}

	// Resolves one of the 27 cells in a 3x3x3 neighborhood without consulting a resource pack.
	bool ConnectedTextureFace::IsConnected(ConnectedTextureRules::Connect mode,
		const ConnectedTextureRules::Position& offset) const
	{
		for (qint64 coordinate : offset)
		{
			if (coordinate < -1 || coordinate > 1)
			{
				return false;
			}
		}
		int bitIndex = static_cast<int>((offset[2] + 1) * 9 + (offset[1] + 1) * 3 + offset[0] + 1);
		quint32 mask = matchingTiles;
		if (mode == ConnectedTextureRules::Connect::Block)
		{
			mask = matchingBlocks;
		}
		else if (mode == ConnectedTextureRules::Connect::State)
		{
			mask = matchingStates;
		}
		return (mask & (quint32(1) << bitIndex)) != 0;
	}

	// Serializes the pack-independent face metadata after its native geometry.
	void ConnectedTextureFace::Write(QDataStream& stream) const
	{
		for (qint64 coordinate : position)
		{
			stream << coordinate;
		}
		stream << meshIndex;
		stream << firstVertex;
		stream << matchingBlocks;
		stream << matchingStates;
		stream << matchingTiles;
		stream << textureSlot;
		stream << face;
		stream << axis;
		WriteText(stream, blockState.name);
		stream << static_cast<quint32>(blockState.properties.size());
		for (auto property = blockState.properties.cbegin(); property != blockState.properties.cend(); ++property)
		{
			WriteText(stream, property.key());
			WriteText(stream, property.value());
		}
		stream << quint8(linkedHeight.has_value() ? 1 : 0);
		stream << linkedHeight.value_or(position[1]);
	}

	// Computes the serialized record size without depending on native QString/QMap storage layouts.
	qint64 ConnectedTextureFace::GetWriteBytes() const
	{
		qint64 bytes = 48 + 8 + 9 + blockState.name.toUtf8().size();
		for (auto property = blockState.properties.cbegin(); property != blockState.properties.cend(); ++property)
		{
			bytes += 8 + property.key().toUtf8().size() + property.value().toUtf8().size();
		}
		return bytes;
	}

	// Reads portable fields and validates values before the owning buffer accepts the record.
	bool ConnectedTextureFace::Read(QDataStream& stream, int cacheFormat)
	{
		for (qint64& coordinate : position)
		{
			stream >> coordinate;
		}
		stream >> meshIndex;
		stream >> firstVertex;
		stream >> matchingBlocks;
		stream >> matchingStates;
		stream >> matchingTiles;
		stream >> textureSlot;
		stream >> face;
		stream >> axis;
		blockState = {};
		if (cacheFormat >= 6)
		{
			if (!ReadText(stream, blockState.name))
			{
				return false;
			}
			quint32 properties = 0;
			stream >> properties;
			if (properties > 256 || properties > stream.device()->bytesAvailable() / 8)
			{
				return false;
			}
			for (quint32 propertyIndex = 0; propertyIndex < properties; propertyIndex++)
			{
				QString name;
				QString value;
				if (!ReadText(stream, name) || !ReadText(stream, value) || name.isEmpty() || blockState.properties.contains(name))
				{
					return false;
				}
				blockState.properties.insert(name, value);
			}
		}
		linkedHeight.reset();
		if (cacheFormat >= 7)
		{
			quint8 hasHeight = 0;
			qint64 height = 0;
			stream >> hasHeight;
			stream >> height;
			if (hasHeight > 1 || height > position[1])
			{
				return false;
			}
			if (hasHeight == 1)
			{
				linkedHeight = height;
			}
		}
		constexpr quint32 validNeighborhood = (quint32(1) << 27) - 1;
		quint32 combinedMasks = matchingBlocks | matchingStates | matchingTiles;
		return stream.status() == QDataStream::Ok && textureSlot < 1024 && face < 6 && axis < 3 &&
			(combinedMasks & ~validNeighborhood) == 0;
	}
}
