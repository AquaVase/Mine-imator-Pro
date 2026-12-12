#pragma once

#include <QByteArray>
#include <QStringList>
#include <QVector>
#include <QMap>
#include <array>
#include <functional>
#include <optional>

namespace CppProject
{
	// Owns one resource pack's CTM declarations; no rules or selections are shared between instances.
	class ConnectedTextureRules
	{
	public:
		enum class Method { Fixed, Repeat, Horizontal, Vertical, Ctm, HorizontalVertical, VerticalHorizontal, Top, Random, CtmCompact,
			OverlayFixed, OverlayRandom, OverlayRepeat };
		enum class Connect { Tile, Block, State };
		// Uses Minecraft coordinates (Y up), independent of Mine-imator's native Z-up coordinates.
		enum class Face { Down, Up, North, South, West, East };
		enum class Axis { Y, Z, X };
		using Position = std::array<qint64, 3>;
		// The caller resolves the rule's connection mode against the neighbor at this relative offset.
		using NeighborQuery = std::function<bool(const Position&)>;

		// Preserves a Minecraft resource name and its string-valued properties independently of native state IDs.
		struct BlockState
		{
			QString name;
			QMap<QString, QString> properties;
		};

		// Properties within one block entry are ANDed; comma-separated alternatives within a property are ORed.
		struct BlockMatch
		{
			QString name;
			QMap<QString, QStringList> properties;
		};

		struct Rule
		{
			QString sourcePath;
			QStringList matchTiles;
			QVector<BlockMatch> matchBlocks;
			QVector<std::array<qint32, 2>> heights;
			QStringList tiles;
			Method method = Method::Ctm;
			Connect connect = Connect::Tile;
			int faces = 63;
			int width = 0;
			int height = 0;
			bool hasInnerSeams = false;
			int symmetry = 1;
			int randomLoops = 0;
			bool isLinked = false;
			QVector<qint32> cumulativeWeights;
			qint32 totalWeight = 0;
			QVector<qint32> compactTileIndexes;
		};

		// Loads Minecraft-namespace rules in path order, replacing this pack's previous rules and diagnostics.
		void LoadDirectory(const QString& assetDirectory);
		// Parses one declaration and resolves its PNGs; leaves output unchanged on failure and explains why.
		static bool Parse(const QByteArray& properties, const QString& namespacePath,
			const QString& sourcePath, Rule& output, QString& error);
		// Canonicalizes a Minecraft block texture name; returns empty for unsupported resource names.
		static QString TextureKey(QString name);
		// Normalizes a block resource name, adding the minecraft namespace only when no namespace was specified.
		static QString BlockName(const QString& name);
		// Checks both declared tile and block filters; a missing state property never matches a constrained entry.
		static bool Matches(const Rule& rule, const QString& texture, const BlockState& state);
		// Returns whether a fixed rule can safely replace a shared atlas cell for every block and height.
		static bool IsAtlasReplacement(const Rule& rule);
		// Maps a 47-state CTM topology to one of compact mode's five tile indices.
		static int CompactTileIndex(const Rule& rule, int ctmIndex, int quadrant);
		// Returns the tile index or -1; originalTile identifies the unmodified icon for combined strip precedence.
		static int Select(const Rule& rule, Face face, const Position& position,
			const NeighborQuery& isConnected = {}, Axis axis = Axis::Y, const QString& originalTile = {},
			std::optional<qint64> linkedHeight = {});
		// Returns declarations owned by this pack in deterministic precedence order.
		const QVector<Rule>& Rules() const { return rules; }
		// Returns rejected file paths and their reasons from the most recent load.
		const QStringList& Diagnostics() const { return diagnostics; }

	private:
		QVector<Rule> rules;
		QStringList diagnostics;
	};
}
