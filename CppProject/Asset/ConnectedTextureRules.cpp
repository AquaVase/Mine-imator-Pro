#include "ConnectedTextureRules.hpp"
#include "Render/ShaderPackProperties.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>

namespace CppProject
{
	namespace
	{
		using Rules = ConnectedTextureRules;
		using Position = Rules::Position;
		constexpr int maximumTiles = 4096;

		// Interprets an unsigned 32-bit word as a Java int without implementation-defined narrowing.
		qint32 SignedWord(quint32 word)
		{
			qint64 value = word;
			if (word > 0x7fffffffU)
			{
				value -= 0x100000000LL;
			}
			return static_cast<qint32>(value);
		}

		// Emulates Java's arithmetic right shift while keeping hash overflow defined in unsigned arithmetic.
		quint32 SignedShift(quint32 word, int bits)
		{
			quint32 shifted = word >> bits;
			if ((word & 0x80000000U) != 0)
			{
				shifted |= 0xffffffffU << (32 - bits);
			}
			return shifted;
		}

		// Computes Config.intHash exactly, including Java's signed shifts and wrapping multiplication/addition.
		quint32 RandomHash(quint32 word)
		{
			word = word ^ 61U ^ SignedShift(word, 16);
			word += word << 3;
			word ^= SignedShift(word, 4);
			word *= 668265261U;
			return word ^ SignedShift(word, 15);
		}

		// Tokenizes Java property lists while retaining hyphens inside texture names.
		QStringList Tokens(const QString& value)
		{
			static const QRegularExpression separator("[\\s,]+");
			return value.split(separator, Qt::SkipEmptyParts);
		}

		// Parses random weights, trims extra entries, fills missing entries with their Java-int average, and accumulates them.
		bool ParseWeights(const QString& declaration, Rules::Rule& rule, QString& error)
		{
			QVector<qint32> weights;
			static const QRegularExpression interval("^(\\d+)(?:-(\\d+))?$");
			for (const QString& token : Tokens(declaration))
			{
				auto match = interval.match(token);
				bool hasFirst = false;
				bool hasLast = false;
				qint32 first = match.captured(1).toInt(&hasFirst);
				QString lastText = match.captured(2);
				qint32 last = lastText.isEmpty() ? first : lastText.toInt(&hasLast);
				if (!match.hasMatch() || !hasFirst || (!lastText.isEmpty() && !hasLast) || first > last)
				{
					error = "Invalid CTM random weight: " + token;
					return false;
				}
				for (qint64 weight = first; weight <= last && weights.size() < rule.tiles.size(); weight++)
				{
					weights.append(static_cast<qint32>(weight));
				}
				if (weights.size() == rule.tiles.size())
				{
					break;
				}
			}
			quint32 sum = 0;
			for (qint32 weight : weights)
			{
				sum += static_cast<quint32>(weight);
			}
			qint32 average = weights.isEmpty() ? 0 : SignedWord(sum) / weights.size();
			while (weights.size() < rule.tiles.size())
			{
				weights.append(average);
			}
			sum = 0;
			for (qint32 weight : weights)
			{
				sum += static_cast<quint32>(weight);
				rule.cumulativeWeights.append(SignedWord(sum));
			}
			// OptiFine keeps the cumulative array but uses one as the divisor when its wrapped sum is nonpositive.
			rule.totalWeight = std::max<qint32>(SignedWord(sum), 1);
			return true;
		}

		// Resolves an existing tile within this pack namespace, without retaining its PNG suffix.
		QString TilePath(const QString& namespacePath, const QString& sourcePath, QString name)
		{
			if (name.startsWith("minecraft:"))
			{
				name.remove(0, 10);
			}
			if (name.startsWith("~/"))
			{
				name.replace(0, 2, "optifine/");
			}
			if (name.startsWith('/'))
			{
				name.remove(0, 1);
			}
			if (name.endsWith(".png"))
			{
				name.chop(4);
			}
			static const QRegularExpression validPath("^[a-z0-9_./-]+$");
			if (!validPath.match(name).hasMatch())
			{
				return {};
			}
			bool hasRootPath = name.startsWith("textures/") || name.startsWith("optifine/");
			QString basePath = hasRootPath ? namespacePath : QFileInfo(sourcePath).absolutePath();
			QString resolvedPath = QFileInfo(QDir(basePath).filePath(name + ".png")).canonicalFilePath();
			if (!resolvedPath.startsWith(namespacePath + "/"))
			{
				return {};
			}
			resolvedPath.chop(4);
			return resolvedPath;
		}

		// Expands inclusive numeric intervals and rejects excessive, reversed, or missing tile lists.
		bool ParseTiles(const QString& value, const QString& namespacePath, const QString& sourcePath,
			QStringList& tiles, QString& error)
		{
			static const QRegularExpression interval("^(\\d+)-(\\d+)$");
			QStringList names;
			for (const QString& token : Tokens(value))
			{
				auto match = interval.match(token);
				if (match.hasMatch())
				{
					bool isFirstValid = false;
					bool isLastValid = false;
					int first = match.captured(1).toInt(&isFirstValid);
					int last = match.captured(2).toInt(&isLastValid);
					qint64 intervalSize = qint64(last) - first + 1;
					if (!isFirstValid || !isLastValid || intervalSize <= 0 || intervalSize > maximumTiles - names.size())
					{
						error = "Invalid or excessive tile interval: " + token;
						return false;
					}
					for (qint64 tile = first; tile <= last; tile++)
					{
						names.append(QString::number(tile));
					}
				}
				else
				{
					if (names.size() >= maximumTiles)
					{
						error = "Too many CTM tiles.";
						return false;
					}
					names.append(token);
				}
			}
			if (names.isEmpty())
			{
				error = "No CTM tiles declared.";
				return false;
			}
			for (const QString& name : names)
			{
				if (name == "<skip>" || name == "<default>")
				{
					tiles.append(name);
					continue;
				}
				QString path = TilePath(namespacePath, sourcePath, name);
				if (path.isEmpty())
				{
					error = "Missing or unsupported CTM tile: " + name;
					return false;
				}
				tiles.append(path);
			}
			return true;
		}

		// Parses OptiFine's aliases and combines them into its six-bit Minecraft face mask.
		bool ParseFaces(const QString& value, int& faces, QString& error)
		{
			static const QHash<QString, int> masks = {
				{"down", 1}, {"bottom", 1}, {"up", 2}, {"top", 2}, {"north", 4},
				{"south", 8}, {"west", 16}, {"east", 32}, {"sides", 60}, {"all", 63}
			};
			faces = 0;
			for (const QString& name : Tokens(value.toLower()))
			{
				if (!masks.contains(name))
				{
					error = "Unknown CTM face: " + name;
					return false;
				}
				faces |= masks.value(name);
			}
			if (faces == 0)
			{
				error = "Empty CTM face mask.";
				return false;
			}
			return true;
		}

		// Parses namespaced block entries and their property alternatives without splitting commas between values.
		bool ParseBlocks(const QString& declaration, QVector<Rules::BlockMatch>& blocks, QString& error)
		{
			static const QRegularExpression whitespace("\\s+");
			static const QRegularExpression propertyName("^[a-z0-9_]+$");
			static const QRegularExpression propertyValue("^[a-z0-9_.-]+$");
			for (const QString& entry : declaration.split(whitespace, Qt::SkipEmptyParts))
			{
				QStringList parts = entry.split(':', Qt::KeepEmptyParts);
				int propertyStart = 1;
				QString name = parts[0];
				if (parts.size() > 1 && !parts[1].contains('='))
				{
					name += ":" + parts[1];
					propertyStart = 2;
				}
				Rules::BlockMatch block;
				block.name = Rules::BlockName(name);
				if (block.name.isEmpty())
				{
					error = "Invalid CTM block name: " + name;
					return false;
				}
				for (int property = propertyStart; property < parts.size(); property++)
				{
					QStringList assignment = parts[property].split('=', Qt::KeepEmptyParts);
					if (assignment.size() != 2 || !propertyName.match(assignment[0]).hasMatch() ||
						block.properties.contains(assignment[0]))
					{
						error = "Invalid or repeated CTM block property: " + parts[property];
						return false;
					}
					QStringList values = assignment[1].split(',', Qt::KeepEmptyParts);
					for (const QString& value : values)
					{
						if (!propertyValue.match(value).hasMatch())
						{
							error = "Invalid CTM block property value: " + value;
							return false;
						}
					}
					values.removeDuplicates();
					block.properties.insert(assignment[0], values);
				}
				blocks.append(block);
			}
			if (blocks.isEmpty())
			{
				error = "Empty CTM matchBlocks list.";
				return false;
			}
			return true;
		}

		// Parses OptiFine's signed singleton/range syntax, including parenthesized negative endpoints.
		bool ParseHeights(const QString& declaration, QVector<std::array<qint32, 2>>& heights, QString& error)
		{
			static const QRegularExpression interval("^(\\(-?\\d+\\)|-?\\d+)(?:-(\\(-?\\d+\\)|\\d+))?$");
			for (const QString& token : Tokens(declaration))
			{
				auto match = interval.match(token);
				if (!match.hasMatch())
				{
					error = "Invalid CTM height interval: " + token;
					return false;
				}
				QString lowerText = match.captured(1);
				QString upperText = match.captured(2);
				lowerText.remove('(');
				lowerText.remove(')');
				upperText.remove('(');
				upperText.remove(')');
				if (upperText.isEmpty())
				{
					upperText = lowerText;
				}
				bool hasLower = false;
				bool hasUpper = false;
				qint32 lower = lowerText.toInt(&hasLower);
				qint32 upper = upperText.toInt(&hasUpper);
				if (!hasLower || !hasUpper)
				{
					error = "CTM height exceeds the signed integer range: " + token;
					return false;
				}
				// OptiFine's RangeInt accepts reversed endpoints and stores their minimum/maximum.
				heights.append({std::min(lower, upper), std::max(lower, upper)});
			}
			if (heights.isEmpty())
			{
				error = "Empty CTM heights list.";
				return false;
			}
			return true;
		}

		// Adds two small relative offsets; callers use this only for face-plane and front-layer neighbors.
		Position AddOffsets(const Position& first, const Position& second)
		{
			return {first[0] + second[0], first[1] + second[1], first[2] + second[2]};
		}

		// Returns the opposite of a small relative offset.
		Position Opposite(const Position& offset)
		{
			return {-offset[0], -offset[1], -offset[2]};
		}

		// Selects the four-tile endpoint/middle/isolated layout used by horizontal and vertical rules.
		int StripIndex(bool hasPrevious, bool hasNext)
		{
			if (hasPrevious)
			{
				return hasNext ? 1 : 2;
			}
			return hasNext ? 0 : 3;
		}

		// Maps physical border and missing-corner masks to OptiFine's standard 47-tile layout.
		int CtmIndex(int borders, int missingCorners)
		{
			// Border bits are left, right, bottom, top. Corner bits are RB, LB, RT, LT.
			static const int baseTiles[16] = {0, 3, 1, 2, 12, 15, 13, 14, 36, 39, 37, 38, 24, 27, 25, 26};
			if (borders == 5 && (missingCorners & 2) != 0)
			{
				return 5;
			}
			if (borders == 6 && (missingCorners & 1) != 0)
			{
				return 4;
			}
			if (borders == 9 && (missingCorners & 8) != 0)
			{
				return 17;
			}
			if (borders == 10 && (missingCorners & 4) != 0)
			{
				return 16;
			}
			if (borders == 7)
			{
				static const int bottomCorners[4] = {14, 29, 31, 7};
				return bottomCorners[missingCorners & 3];
			}
			if (borders == 11)
			{
				static const int topCorners[4] = {38, 42, 40, 18};
				return topCorners[(missingCorners >> 2) & 3];
			}
			if (borders == 13)
			{
				static const int leftCorners[4] = {27, 41, 43, 19};
				int cornerPair = ((missingCorners >> 1) & 1) | ((missingCorners >> 2) & 2);
				return leftCorners[cornerPair];
			}
			if (borders == 14)
			{
				static const int rightCorners[4] = {25, 30, 28, 6};
				int cornerPair = (missingCorners & 1) | ((missingCorners >> 1) & 2);
				return rightCorners[cornerPair];
			}
			if (borders == 15)
			{
				static const int enclosedCorners[16] = {26, 32, 33, 11, 44, 10, 35, 20, 45, 34, 23, 8, 22, 21, 9, 46};
				return enclosedCorners[missingCorners];
			}
			return baseTiles[borders];
		}
	}

	// Returns the native static-sheet key for a supported Minecraft block texture name.
	QString ConnectedTextureRules::TextureKey(QString name)
	{
		if (name.startsWith("minecraft:"))
		{
			name.remove(0, 10);
		}
		if (name.startsWith("textures/"))
		{
			name.remove(0, 9);
		}
		if (name.endsWith(".png"))
		{
			name.chop(4);
		}
		if (!name.contains('/'))
		{
			name.prepend("block/");
		}
		static const QRegularExpression blockPath("^block/[a-z0-9_/-]+$");
		return blockPath.match(name).hasMatch() ? name : QString();
	}

	// Canonicalizes a named block without relying on version-specific numeric Minecraft registry IDs.
	QString ConnectedTextureRules::BlockName(const QString& name)
	{
		QString canonical = name.contains(':') ? name : "minecraft:" + name;
		static const QRegularExpression resourceName("^[a-z0-9_.-]+:[a-z0-9_./-]+$");
		return resourceName.match(canonical).hasMatch() ? canonical : QString();
	}

	// Matches each declared filter independently; both block and tile filters constrain rules that declare both.
	bool ConnectedTextureRules::Matches(const Rule& rule, const QString& texture, const BlockState& state)
	{
		if (!rule.matchTiles.isEmpty() && !rule.matchTiles.contains(texture))
		{
			return false;
		}
		if (rule.matchBlocks.isEmpty())
		{
			return !rule.matchTiles.isEmpty();
		}
		QString name = BlockName(state.name);
		for (const BlockMatch& block : rule.matchBlocks)
		{
			if (block.name != name)
			{
				continue;
			}
			bool hasProperties = true;
			for (auto property = block.properties.cbegin(); property != block.properties.cend(); ++property)
			{
				if (!state.properties.contains(property.key()) || !property.value().contains(state.properties.value(property.key())))
				{
					hasProperties = false;
					break;
				}
			}
			if (hasProperties)
			{
				return true;
			}
		}
		return false;
	}

	// Conditional fixed rules must remain face selections instead of overwriting every instance of an atlas tile.
	bool ConnectedTextureRules::IsAtlasReplacement(const Rule& rule)
	{
		return rule.method == Method::Fixed && rule.faces == 63 && rule.matchBlocks.isEmpty() && rule.heights.isEmpty() &&
			!rule.tiles.isEmpty() && !rule.tiles.first().startsWith('<');
	}

	// Returns an explicit compact mapping or the five-tile OptiFine default for a CTM quadrant.
	int ConnectedTextureRules::CompactTileIndex(const Rule& rule, int ctmIndex, int quadrant)
	{
		static const int defaultTiles[47][4] = {
			{0, 0, 0, 0}, {0, 3, 0, 3}, {3, 3, 3, 3}, {3, 0, 3, 0}, {0, 3, 2, 4},
			{3, 0, 4, 2}, {2, 4, 2, 4}, {3, 3, 4, 4}, {4, 1, 4, 4}, {4, 4, 4, 1},
			{1, 4, 1, 4}, {1, 1, 4, 4}, {0, 0, 2, 2}, {0, 3, 2, 1}, {3, 3, 1, 1},
			{3, 0, 1, 2}, {2, 4, 0, 3}, {4, 2, 3, 0}, {4, 4, 3, 3}, {4, 2, 4, 2},
			{1, 4, 4, 4}, {4, 4, 1, 4}, {4, 4, 1, 1}, {4, 1, 4, 1}, {2, 2, 2, 2},
			{2, 1, 2, 1}, {1, 1, 1, 1}, {1, 2, 1, 2}, {2, 4, 2, 1}, {3, 3, 1, 4},
			{2, 1, 2, 4}, {3, 3, 4, 1}, {1, 1, 1, 4}, {1, 1, 4, 1}, {4, 1, 1, 4},
			{1, 4, 4, 1}, {2, 2, 0, 0}, {2, 1, 0, 3}, {1, 1, 3, 3}, {1, 2, 3, 0},
			{4, 1, 3, 3}, {1, 2, 4, 2}, {1, 4, 3, 3}, {4, 2, 1, 2}, {1, 4, 1, 1},
			{4, 1, 1, 1}, {4, 4, 4, 4}
		};
		if (ctmIndex < 0 || ctmIndex >= 47 || quadrant < 0 || quadrant >= 4)
		{
			return -1;
		}
		if (rule.compactTileIndexes.size() == 47 && rule.compactTileIndexes[ctmIndex] >= 0)
		{
			return rule.compactTileIndexes[ctmIndex];
		}
		return defaultTiles[ctmIndex][quadrant];
	}

	// Validates one rule and its source-relative images, committing output only when every field succeeds.
	bool ConnectedTextureRules::Parse(const QByteArray& source, const QString& namespacePath,
		const QString& sourcePath, Rule& output, QString& error)
	{
		error.clear();
		QString root = QFileInfo(namespacePath).canonicalFilePath();
		QString canonicalSource = QFileInfo(sourcePath).canonicalFilePath();
		if (root.isEmpty() || !canonicalSource.startsWith(root + "/") || source.size() > 65536)
		{
			error = "CTM rule is outside its namespace or exceeds the property size limit.";
			return false;
		}
		ShaderPackProperties parser;
		if (!parser.Parse(source, error))
		{
			return false;
		}
		auto properties = parser.GetProperties("");
		static const QSet<QString> supportedKeys = {"method", "matchTiles", "matchBlocks", "heights", "tiles", "faces", "connect",
			"width", "height", "innerSeams", "weights", "symmetry", "randomLoops", "linked", "layer"};
		for (auto entry = properties.cbegin(); entry != properties.cend(); ++entry)
		{
			if (!supportedKeys.contains(entry.key()) && !entry.key().startsWith("ctm."))
			{
				error = "Unsupported CTM property: " + entry.key();
				return false;
			}
		}
		Rule rule;
		rule.sourcePath = canonicalSource;
		static const QHash<QString, Method> methods = {{"fixed", Method::Fixed}, {"repeat", Method::Repeat},
			{"horizontal", Method::Horizontal}, {"vertical", Method::Vertical}, {"ctm", Method::Ctm}, {"glass", Method::Ctm},
			{"horizontal+vertical", Method::HorizontalVertical}, {"h+v", Method::HorizontalVertical},
			{"vertical+horizontal", Method::VerticalHorizontal}, {"v+h", Method::VerticalHorizontal}, {"top", Method::Top},
			{"random", Method::Random}, {"ctm_compact", Method::CtmCompact}, {"overlay_fixed", Method::OverlayFixed},
			{"overlay_random", Method::OverlayRandom}, {"overlay_repeat", Method::OverlayRepeat}};
		QString method = properties.value("method", "ctm");
		if (!methods.contains(method))
		{
			error = "Unsupported CTM method: " + method;
			return false;
		}
		rule.method = methods.value(method);
		static const QHash<QString, Connect> connections = {{"tile", Connect::Tile}, {"block", Connect::Block}, {"state", Connect::State}};
		for (const QString& match : Tokens(properties.value("matchTiles")))
		{
			QString key = TextureKey(match);
			if (key.isEmpty())
			{
				error = "Unsupported CTM match texture: " + match;
				return false;
			}
			if (!rule.matchTiles.contains(key))
			{
				rule.matchTiles.append(key);
			}
		}
		if (properties.contains("matchBlocks") && !ParseBlocks(properties.value("matchBlocks"), rule.matchBlocks, error))
		{
			return false;
		}
		if (properties.contains("matchTiles") && rule.matchTiles.isEmpty())
		{
			error = "Empty CTM matchTiles list.";
			return false;
		}
		if (rule.matchBlocks.isEmpty() && rule.matchTiles.isEmpty())
		{
			QString inferredName = QFileInfo(canonicalSource).completeBaseName();
			if (inferredName.startsWith("block_"))
			{
				if (!ParseBlocks(inferredName.mid(6), rule.matchBlocks, error))
				{
					return false;
				}
			}
			else
			{
				QString texture = TextureKey(inferredName);
				if (texture.isEmpty())
				{
					error = "Could not infer a CTM block or texture filter from its filename.";
					return false;
				}
				rule.matchTiles.append(texture);
			}
		}
		QString defaultConnection = rule.matchBlocks.isEmpty() ? "tile" : "block";
		QString connection = properties.value("connect", defaultConnection);
		if (!connections.contains(connection))
		{
			error = "Unsupported CTM connection: " + connection;
			return false;
		}
		rule.connect = connections.value(connection);
		if (properties.contains("heights") && !ParseHeights(properties.value("heights"), rule.heights, error))
		{
			return false;
		}
		if (!ParseFaces(properties.value("faces", "all"), rule.faces, error))
		{
			return false;
		}
		QString seams = properties.value("innerSeams", "false");
		if (seams != "true" && seams != "false")
		{
			error = "innerSeams must be true or false.";
			return false;
		}
		rule.hasInnerSeams = seams == "true";
		QString tiles = properties.value("tiles");
		if (!properties.contains("tiles") && rule.method == Method::Ctm)
		{
			tiles = "0-11 16-27 32-43 48-58";
		}
		if (!properties.contains("tiles") && rule.method == Method::Horizontal)
		{
			tiles = "12-15";
		}
		if (!properties.contains("tiles") && rule.method == Method::Top)
		{
			tiles = "66";
		}
		if (!properties.contains("tiles") && rule.method == Method::CtmCompact)
		{
			tiles = "0-4";
		}
		if (!ParseTiles(tiles, root, canonicalSource, rule.tiles, error))
		{
			return false;
		}
		int expectedTiles = 4;
		if (rule.method == Method::Random || rule.method == Method::OverlayRandom)
		{
			expectedTiles = rule.tiles.size();
			static const QHash<QString, int> symmetries = {{"none", 1}, {"opposite", 2}, {"all", 6}};
			QString symmetry = properties.value("symmetry", "none");
			bool hasLoops = false;
			rule.randomLoops = properties.value("randomLoops", "0").toInt(&hasLoops);
			QString linked = properties.value("linked", "false");
			if (!symmetries.contains(symmetry) || !hasLoops || rule.randomLoops < 0 || rule.randomLoops > 9 ||
				(linked != "true" && linked != "false"))
			{
				error = "Invalid CTM random symmetry, randomLoops, or linked value.";
				return false;
			}
			rule.symmetry = symmetries.value(symmetry);
			rule.isLinked = linked == "true";
			if (properties.contains("weights") && !ParseWeights(properties.value("weights"), rule, error))
			{
				return false;
			}
		}
		else if (rule.method == Method::Fixed || rule.method == Method::Top || rule.method == Method::OverlayFixed)
		{
			expectedTiles = 1;
		}
		else if (rule.method == Method::HorizontalVertical || rule.method == Method::VerticalHorizontal)
		{
			expectedTiles = 7;
		}
		else if (rule.method == Method::CtmCompact)
		{
			expectedTiles = 5;
		}
		else if (rule.method == Method::Ctm)
		{
			expectedTiles = 47;
		}
		else if (rule.method == Method::Repeat || rule.method == Method::OverlayRepeat)
		{
			bool hasWidth = false;
			bool hasHeight = false;
			rule.width = properties.value("width").toInt(&hasWidth);
			rule.height = properties.value("height").toInt(&hasHeight);
			qint64 tileCount = qint64(rule.width) * rule.height;
			if (!hasWidth || !hasHeight || rule.width <= 0 || rule.height <= 0 || tileCount > maximumTiles)
			{
				error = "Invalid CTM repeat dimensions.";
				return false;
			}
			expectedTiles = int(tileCount);
		}
		bool hasValidCount = rule.tiles.size() == expectedTiles;
		if (rule.method == Method::Ctm || rule.method == Method::CtmCompact)
		{
			hasValidCount = rule.tiles.size() >= expectedTiles;
		}
		if (!hasValidCount)
		{
			error = "Invalid tile count for CTM method: " + method;
			return false;
		}
		if (rule.method == Method::CtmCompact)
		{
			rule.compactTileIndexes.fill(-1, 47);
			for (auto entry = properties.cbegin(); entry != properties.cend(); ++entry)
			{
				if (!entry.key().startsWith("ctm."))
				{
					continue;
				}
				bool hasIndex = false;
				bool hasTile = false;
				int ctmIndex = entry.key().mid(4).toInt(&hasIndex);
				int tileIndex = entry.value().toInt(&hasTile);
				if (!hasIndex || !hasTile || ctmIndex < 0 || ctmIndex >= 47 || tileIndex < 0 || tileIndex >= rule.tiles.size())
				{
					error = "Invalid compact CTM tile mapping: " + entry.key();
					return false;
				}
				rule.compactTileIndexes[ctmIndex] = tileIndex;
			}
		}
		output = rule;
		return true;
	}

	// Replaces this object's pack declarations in path order and retains the reason for every rejected rule.
	void ConnectedTextureRules::LoadDirectory(const QString& assetDirectory)
	{
		rules.clear();
		diagnostics.clear();
		QString root = QFileInfo(QDir(assetDirectory).filePath("assets/minecraft")).canonicalFilePath();
		if (root.isEmpty())
		{
			return;
		}
		QDirIterator iterator(root + "/optifine/ctm", {"*.properties"}, QDir::Files, QDirIterator::Subdirectories);
		QStringList paths;
		while (iterator.hasNext())
		{
			paths.append(iterator.next());
		}
		paths.sort();
		for (const QString& path : paths)
		{
			QFile file(path);
			if (!QFileInfo(file).canonicalFilePath().startsWith(root + "/") ||
				!file.open(QIODevice::ReadOnly) || file.size() > 65536)
			{
				diagnostics.append(path + ": Unreadable or excessive CTM rule.");
				continue;
			}
			Rule rule;
			QString error;
			if (Parse(file.readAll(), root, path, rule, error))
			{
				rules.append(rule);
			}
			else
			{
				diagnostics.append(path + ": " + error);
			}
		}
	}

	// Selects one tile from Minecraft coordinates and a caller-supplied neighbor predicate for this rule.
	int ConnectedTextureRules::Select(const Rule& rule, Face face, const Position& position,
		const NeighborQuery& isConnected, Axis axis, const QString& originalTile, std::optional<qint64> linkedHeight)
	{
		int side = int(face);
		int axisIndex = int(axis);
		if (side < 0 || side >= 6 || axisIndex < 0 || axisIndex >= 3 || rule.tiles.isEmpty())
		{
			return -1;
		}
		if (!rule.heights.isEmpty())
		{
			bool hasHeight = false;
			for (const auto& range : rule.heights)
			{
				hasHeight = hasHeight || (position[1] >= range[0] && position[1] <= range[1]);
			}
			if (!hasHeight)
			{
				return -1;
			}
		}
		// Pillar face restrictions rotate with the block axis, as in OptiFine's fixSideByAxis.
		static const int faceByAxis[3][6] = {{0, 1, 2, 3, 4, 5}, {2, 3, 1, 0, 4, 5}, {4, 5, 2, 3, 1, 0}};
		if ((rule.faces & (1 << faceByAxis[axisIndex][side])) == 0)
		{
			return -1;
		}
		if (rule.method == Method::Fixed || rule.method == Method::OverlayFixed)
		{
			return rule.tiles.size() == 1 ? 0 : -1;
		}
		if (rule.method == Method::Random || rule.method == Method::OverlayRandom)
		{
			if (rule.tiles.size() == 1)
			{
				return 0;
			}
			if ((rule.symmetry != 1 && rule.symmetry != 2 && rule.symmetry != 6) || rule.randomLoops < 0 || rule.randomLoops > 9 ||
				(rule.isLinked && !linkedHeight.has_value()))
			{
				return -1;
			}
			int seedFace = side / rule.symmetry * rule.symmetry;
			qint64 seedHeight = rule.isLinked ? linkedHeight.value() : position[1];
			quint32 seed = RandomHash(static_cast<quint32>(seedFace + 37));
			seed = RandomHash(seed + static_cast<quint32>(position[0]));
			seed = RandomHash(seed + static_cast<quint32>(position[2]));
			seed = RandomHash(seed + static_cast<quint32>(seedHeight));
			seed &= 0x7fffffffU;
			for (int loop = 0; loop < rule.randomLoops; loop++)
			{
				seed = RandomHash(seed);
			}
			if (rule.cumulativeWeights.isEmpty())
			{
				return static_cast<int>(seed % static_cast<quint32>(rule.tiles.size()));
			}
			if (rule.cumulativeWeights.size() != rule.tiles.size() || rule.totalWeight <= 0)
			{
				return -1;
			}
			qint32 weightedSeed = static_cast<qint32>(seed % static_cast<quint32>(rule.totalWeight));
			for (int tile = 0; tile < rule.cumulativeWeights.size(); tile++)
			{
				if (weightedSeed < rule.cumulativeWeights[tile])
				{
					return tile;
				}
			}
			return 0;
		}
		if (rule.method == Method::Repeat || rule.method == Method::OverlayRepeat)
		{
			if (rule.width <= 0 || rule.height <= 0 || qint64(rule.width) * rule.height != rule.tiles.size())
			{
				return -1;
			}
			// Take residues before negation so INT64_MIN and INT64_MAX also remain well-defined.
			qint64 horizontal = position[0] % rule.width;
			qint64 vertical = position[2] % rule.height;
			switch (face)
			{
				case Face::Down:
					vertical = -vertical - 1;
					break;
				case Face::Up:
					break;
				case Face::North:
					horizontal = -horizontal - 1;
					vertical = -(position[1] % rule.height);
					break;
				case Face::South:
					vertical = -(position[1] % rule.height);
					break;
				case Face::West:
					horizontal = position[2] % rule.width;
					vertical = -(position[1] % rule.height);
					break;
				case Face::East:
					horizontal = -(position[2] % rule.width) - 1;
					vertical = -(position[1] % rule.height);
					break;
			}
			horizontal = (horizontal % rule.width + rule.width) % rule.width;
			vertical = (vertical % rule.height + rule.height) % rule.height;
			return int(vertical * rule.width + horizontal);
		}
		if (!isConnected)
		{
			return -1;
		}
		if (rule.method == Method::Top)
		{
			// Top rules connect toward the positive pillar axis, and exclude both end-cap faces.
			static const Position positiveAxes[3] = {{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};
			if (rule.tiles.size() != 1 || side / 2 == axisIndex)
			{
				return -1;
			}
			return isConnected(positiveAxes[axisIndex]) ? 0 : -1;
		}
		static const Position leftByAxis[3][6] = {
			{{-1, 0, 0}, {-1, 0, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 0, -1}, {0, 0, 1}},
			{{1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {0, -1, 0}, {0, 1, 0}},
			{{0, 0, 1}, {0, 0, -1}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, -1}}
		};
		static const Position bottomByAxis[3][6] = {
			{{0, 0, -1}, {0, 0, 1}, {0, -1, 0}, {0, -1, 0}, {0, -1, 0}, {0, -1, 0}},
			{{0, 0, 1}, {0, 0, 1}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, 1}},
			{{-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {0, -1, 0}, {0, 1, 0}}
		};
		if (rule.method == Method::Horizontal || rule.method == Method::Vertical)
		{
			if (rule.tiles.size() != 4)
			{
				return -1;
			}
			Position previous = leftByAxis[axisIndex][side];
			if (rule.method == Method::Vertical)
			{
				previous = bottomByAxis[axisIndex][side];
			}
			return StripIndex(isConnected(previous), isConnected(Opposite(previous)));
		}
		if (rule.method == Method::HorizontalVertical || rule.method == Method::VerticalHorizontal)
		{
			if (rule.tiles.size() != 7)
			{
				return -1;
			}
			Position horizontal = leftByAxis[axisIndex][side];
			Position vertical = bottomByAxis[axisIndex][side];
			Position primary = rule.method == Method::HorizontalVertical ? horizontal : vertical;
			Position secondary = rule.method == Method::HorizontalVertical ? vertical : horizontal;
			int primaryIndex = StripIndex(isConnected(primary), isConnected(Opposite(primary)));
			const QString& primaryTile = rule.tiles[primaryIndex];
			// OptiFine compares icon identity, so aliases of tile 3 and the original icon also fall through.
			if (primaryTile != rule.tiles[3] && primaryTile != originalTile)
			{
				return primaryIndex;
			}
			int secondaryIndex = StripIndex(isConnected(secondary), isConnected(Opposite(secondary)));
			for (int stripIndex = 0; stripIndex < 3; stripIndex++)
			{
				if (rule.tiles[secondaryIndex] == rule.tiles[stripIndex])
				{
					return stripIndex + 4;
				}
			}
			return secondaryIndex;
		}
		if ((rule.method != Method::Ctm && rule.method != Method::CtmCompact) ||
			rule.tiles.size() < (rule.method == Method::CtmCompact ? 5 : 47))
		{
			return -1;
		}
		// CTM's face plane stays in world orientation; pillar axes only rotate horizontal/vertical methods.
		Position left = leftByAxis[0][side];
		Position right = Opposite(left);
		Position bottom = bottomByAxis[0][side];
		Position top = Opposite(bottom);
		static const Position normals[6] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
		// Inner seams disconnect a neighbor when its front layer also contains a matching block.
		auto hasConnection = [&](const Position& offset)
		{
			if (!isConnected(offset))
			{
				return false;
			}
			return !rule.hasInnerSeams || !isConnected(AddOffsets(offset, normals[side]));
		};
		std::array<Position, 4> borders = {left, right, bottom, top};
		std::array<Position, 4> corners = {AddOffsets(right, bottom), AddOffsets(left, bottom),
			AddOffsets(right, top), AddOffsets(left, top)};
		int borderMask = 0;
		int missingCornerMask = 0;
		for (int neighbor = 0; neighbor < 4; neighbor++)
		{
			if (hasConnection(borders[neighbor]))
			{
				borderMask |= 1 << neighbor;
			}
			if (!hasConnection(corners[neighbor]))
			{
				missingCornerMask |= 1 << neighbor;
			}
		}
		return CtmIndex(borderMask, missingCornerMask);
	}
}
