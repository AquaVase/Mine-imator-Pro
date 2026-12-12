#include "Asset/ConnectedTextureRules.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QSet>
#include <QTemporaryDir>
#include <iostream>
#include <limits>

namespace
{
	using Rules = CppProject::ConnectedTextureRules;
	using Position = Rules::Position;

	// Writes a declaration to the single fixture rule file; returns false on I/O failure.
	bool WriteRule(const QString& path, const QByteArray& contents)
	{
		QFile file(path);
		return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(contents) == contents.size();
	}

	// Exercises parsing, interval limits, face aliases, defaults, file precedence, and pack ownership.
	bool CheckDeclarations()
	{
		QTemporaryDir fixture;
		QDir pack(fixture.path());
		QString relativeRoot = "assets/minecraft";
		QString relativeTiles = relativeRoot + "/optifine/ctm/stone";
		if (!fixture.isValid() || !pack.mkpath(relativeTiles))
		{
			return false;
		}
		QString root = pack.filePath(relativeRoot);
		QString tileRoot = pack.filePath(relativeTiles);
		QString rulePath = tileRoot + "/stone.properties";
		QImage image(1, 1, QImage::Format_RGBA8888);
		image.fill(Qt::white);
		for (int tile = 0; tile < 67; tile++)
		{
			if (!image.save(tileRoot + "/" + QString::number(tile) + ".png"))
			{
				return false;
			}
		}
		QByteArray contents = "method=repeat\nmatchTiles=minecraft:block/stone textures/block/stone.png\n"
			"tiles=0-5\nwidth=3\nheight=2\nfaces=top,sides\nconnect=state\n";
		if (!WriteRule(rulePath, contents))
		{
			return false;
		}
		Rules::Rule rule;
		QString error;
		if (!Rules::Parse(contents, root, rulePath, rule, error) || rule.method != Rules::Method::Repeat ||
			rule.matchTiles != QStringList({"block/stone"}) || rule.tiles.size() != 6 || rule.faces != 62 ||
			rule.connect != Rules::Connect::State || !rule.tiles[5].endsWith("/5"))
		{
			std::cerr << "CTM repeat parsing failed: " << error.toStdString() << '\n';
			return false;
		}
		Rules originalPack;
		originalPack.LoadDirectory(pack.path());
		if (originalPack.Rules().size() != 1 || !originalPack.Diagnostics().isEmpty())
		{
			return false;
		}
		QByteArray ctm = "matchTiles=stone\ninnerSeams=true\n";
		if (!WriteRule(rulePath, ctm))
		{
			return false;
		}
		Rules updatedPack;
		updatedPack.LoadDirectory(pack.path());
		if (updatedPack.Rules().size() != 1 || updatedPack.Rules()[0].tiles.size() != 47 ||
			!updatedPack.Rules()[0].hasInnerSeams || !updatedPack.Rules()[0].tiles[12].endsWith("/16") ||
			!updatedPack.Rules()[0].tiles.last().endsWith("/58") || originalPack.Rules()[0].method != Rules::Method::Repeat)
		{
			std::cerr << "CTM default tile intervals or pack isolation failed.\n";
			return false;
		}
		// A second load on one instance must replace its rules, without clearing the other instance.
		updatedPack.LoadDirectory(pack.filePath("absent-pack"));
		if (!updatedPack.Rules().isEmpty() || originalPack.Rules().size() != 1)
		{
			return false;
		}
		const QByteArray invalidDeclarations[] = {
			"method=repeat\nmatchTiles=stone\ntiles=0-5\nwidth=2\nheight=2\n",
			"method=repeat\nmatchTiles=stone\ntiles=0\nwidth=2147483647\nheight=2147483647\n",
			"method=fixed\nmatchTiles=stone\ntiles=0-4096\n",
			"method=fixed\nmatchTiles=stone\ntiles=2147483647-2147483648\n",
			"method=fixed\nmatchTiles=stone\ntiles=5-3\n",
			"method=fixed\nmatchTiles=stone\ntiles=not-present\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\nfaces=sideways\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\ninnerSeams=1\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\nconnect=unsupported\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\nbiomes=plains\n",
			"method=ctm\nmatchTiles=stone\ntiles=0-45\n",
			"method=fixed\nmatchBlocks=oak_log:axis=\ntiles=0\n",
			"method=fixed\nmatchBlocks=oak_log:axis=x:axis=y\ntiles=0\n",
			"method=fixed\nmatchBlocks=oak_log:axis=x,\ntiles=0\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\nheights=-64--1\n",
			"method=fixed\nmatchTiles=stone\ntiles=0\nheights=999999999999\n",
			"method=vertical\nmatchTiles=stone\ntiles=0-2\n",
			"method=h+v\nmatchTiles=stone\ntiles=0-5\n",
			"method=v+h\nmatchTiles=stone\ntiles=0-7\n",
			"method=top\nmatchTiles=stone\ntiles=0-1\n"
		};
		for (const QByteArray& invalid : invalidDeclarations)
		{
			Rules::Rule rejected = rule;
			if (Rules::Parse(invalid, root, rulePath, rejected, error) || error.isEmpty() || rejected.tiles != rule.tiles)
			{
				std::cerr << "CTM accepted invalid properties or partially replaced a valid rule.\n";
				return false;
			}
		}
		// Keep testing one rule file as its configuration changes, rather than copying the pack.
		QByteArray horizontal = "method=horizontal\nmatchTiles=stone\n";
		if (!WriteRule(rulePath, horizontal))
		{
			return false;
		}
		updatedPack.LoadDirectory(pack.path());
		if (updatedPack.Rules().size() != 1 || !updatedPack.Rules()[0].tiles.first().endsWith("/12"))
		{
			return false;
		}
		QByteArray conditional = "method=fixed\nmatchBlocks=minecraft:oak_log:axis=x,z:waterlogged=false moss_block example:painted:shade=red,blue\n"
			"matchTiles=oak_log\ntiles=0\nheights=(-64)-(-1),5,16-8\n";
		Rules::Rule predicate;
		if (!Rules::Parse(conditional, root, rulePath, predicate, error) || predicate.matchBlocks.size() != 3 ||
			predicate.connect != Rules::Connect::Block || predicate.heights.size() != 3 || Rules::IsAtlasReplacement(predicate))
		{
			std::cerr << "CTM block/property/height parsing failed: " << error.toStdString() << '\n';
			return false;
		}
		Rules::BlockState log;
		log.name = "minecraft:oak_log";
		log.properties = {{"axis", "z"}, {"waterlogged", "false"}};
		if (!Rules::Matches(predicate, "block/oak_log", log) || Rules::Matches(predicate, "block/stone", log))
		{
			return false;
		}
		log.properties["axis"] = "y";
		if (Rules::Matches(predicate, "block/oak_log", log))
		{
			return false;
		}
		log.properties["axis"] = "x";
		log.properties.remove("waterlogged");
		if (Rules::Matches(predicate, "block/oak_log", log))
		{
			return false;
		}
		const qint64 heights[] = {-65, -64, -1, 0, 5, 8, 16, 17};
		const int expectedHeightTiles[] = {-1, 0, 0, -1, 0, 0, 0, -1};
		for (int height = 0; height < 8; height++)
		{
			if (Rules::Select(predicate, Rules::Face::Up, {0, heights[height], 0}) != expectedHeightTiles[height])
			{
				return false;
			}
		}
		Rules::BlockState custom;
		custom.name = "example:painted";
		custom.properties.insert("shade", "blue");
		if (!Rules::Matches(predicate, "block/oak_log", custom))
		{
			return false;
		}
		custom.name = "minecraft:painted";
		if (Rules::Matches(predicate, "block/oak_log", custom))
		{
			return false;
		}
		QByteArray implicit = "method=fixed\ntiles=0\n";
		if (!Rules::Parse(implicit, root, rulePath, predicate, error) ||
			predicate.matchTiles != QStringList({"block/stone"}) || predicate.connect != Rules::Connect::Tile)
		{
			return false;
		}
		QByteArray randomDeclaration = "method=random\nmatchTiles=stone\ntiles=0-2\nweights=1,3,2\nsymmetry=opposite\nrandomLoops=2\nlinked=true\n";
		if (!Rules::Parse(randomDeclaration, root, rulePath, predicate, error) || predicate.method != Rules::Method::Random ||
			predicate.symmetry != 2 || predicate.randomLoops != 2 || !predicate.isLinked || predicate.totalWeight != 6 ||
			predicate.cumulativeWeights != QVector<qint32>({1, 4, 6}))
		{
			return false;
		}
		QByteArray specialDeclaration = "method=fixed\nmatchTiles=stone\ntiles=<skip>\n";
		if (!Rules::Parse(specialDeclaration, root, rulePath, predicate, error) || predicate.tiles != QStringList({"<skip>"}) ||
			Rules::IsAtlasReplacement(predicate))
		{
			return false;
		}
		QByteArray compactDeclaration = "method=ctm_compact\nmatchTiles=stone\ntiles=0-4\nctm.1=4\n";
		if (!Rules::Parse(compactDeclaration, root, rulePath, predicate, error) || predicate.method != Rules::Method::CtmCompact ||
			predicate.tiles.size() != 5 || predicate.compactTileIndexes.size() != 47 ||
			Rules::CompactTileIndex(predicate, 1, 0) != 4 || Rules::CompactTileIndex(predicate, 4, 2) != 2)
		{
			return false;
		}
		Rules::Rule compactRule = predicate;
		auto allNeighbors = [](const Position&)
		{
			return true;
		};
		if (Rules::Select(compactRule, Rules::Face::South, {0, 0, 0}, allNeighbors) != 26 ||
			Rules::CompactTileIndex(compactRule, 26, 0) != 1 || Rules::CompactTileIndex(compactRule, 26, 3) != 1)
		{
			return false;
		}
		QByteArray overlayDeclaration = "method=overlay_fixed\nmatchTiles=stone\ntiles=0\nlayer=cutout\n";
		if (!Rules::Parse(overlayDeclaration, root, rulePath, predicate, error) ||
			predicate.method != Rules::Method::OverlayFixed || predicate.tiles.size() != 1)
		{
			return false;
		}
		const QString combinedNames[] = {"horizontal+vertical", "h+v", "vertical+horizontal", "v+h"};
		for (int method = 0; method < 4; method++)
		{
			QByteArray declaration = "method=" + combinedNames[method].toUtf8() + "\nmatchTiles=stone\ntiles=0-6\n";
			Rules::Method expectedMethod = method < 2 ? Rules::Method::HorizontalVertical : Rules::Method::VerticalHorizontal;
			if (!Rules::Parse(declaration, root, rulePath, predicate, error) || predicate.method != expectedMethod)
			{
				return false;
			}
		}
		if (!Rules::Parse("method=top\nmatchTiles=stone\n", root, rulePath, predicate, error) ||
			predicate.method != Rules::Method::Top || !predicate.tiles.first().endsWith("/66") || Rules::IsAtlasReplacement(predicate))
		{
			return false;
		}
		QString inferredPath = tileRoot + "/block_oak_log.properties";
		if (!QFile::rename(rulePath, inferredPath))
		{
			return false;
		}
		bool hasInferredBlock = Rules::Parse(implicit, root, inferredPath, predicate, error);
		if (!QFile::rename(inferredPath, rulePath) || !hasInferredBlock || predicate.matchBlocks.size() != 1 ||
			predicate.matchBlocks[0].name != "minecraft:oak_log" || predicate.connect != Rules::Connect::Block)
		{
			return false;
		}
		QString firstPath = tileRoot + "/a.properties";
		QByteArray fixed = "method=fixed\nmatchTiles=stone\ntiles=0-0\n";
		if (!WriteRule(firstPath, fixed))
		{
			return false;
		}
		updatedPack.LoadDirectory(pack.path());
		if (updatedPack.Rules().size() != 2 || updatedPack.Rules()[0].method != Rules::Method::Fixed)
		{
			return false;
		}
		if (!WriteRule(rulePath, invalidDeclarations[9]))
		{
			return false;
		}
		updatedPack.LoadDirectory(pack.path());
		return updatedPack.Rules().size() == 1 && updatedPack.Diagnostics().size() == 1;
	}

	// Creates a selectable rule without I/O for exhaustive geometry-independent topology checks.
	Rules::Rule SelectionRule(Rules::Method method, int tileCount);

	// Verifies OptiFine's random hash, symmetry groups, weights, loops, and linked-column seed height.
	bool CheckRandom()
	{
		Rules::Rule rule = SelectionRule(Rules::Method::Random, 5);
		rule.randomLoops = 2;
		const Position positions[] = {{0, 0, 0}, {3, 5, -2}, {-4, 12, 7}};
		const int expected[3][6] = {{2, 1, 0, 0, 1, 2}, {0, 0, 1, 3, 2, 3}, {2, 2, 1, 1, 4, 2}};
		for (int positionIndex = 0; positionIndex < 3; positionIndex++)
		{
			for (int face = 0; face < 6; face++)
			{
				if (Rules::Select(rule, Rules::Face(face), positions[positionIndex]) != expected[positionIndex][face])
				{
					std::cerr << "Random base mismatch " << positionIndex << "," << face << ": " <<
						Rules::Select(rule, Rules::Face(face), positions[positionIndex]) << "\n";
					return false;
				}
			}
		}
		rule.symmetry = 2;
		const int symmetryExpected[6] = {0, 0, 1, 1, 2, 2};
		for (int face = 0; face < 6; face++)
		{
			if (Rules::Select(rule, Rules::Face(face), {3, 5, -2}) != symmetryExpected[face])
			{
				std::cerr << "Random symmetry mismatch " << face << ": " << Rules::Select(rule, Rules::Face(face), {3, 5, -2}) << "\n";
				return false;
			}
		}
		rule.symmetry = 1;
		rule.tiles.clear();
		rule.tiles.append("0");
		rule.tiles.append("1");
		rule.tiles.append("2");
		rule.cumulativeWeights = {1, 4, 6};
		rule.totalWeight = 6;
		const int weightedExpected[6] = {1, 0, 1, 0, 0, 2};
		for (int face = 0; face < 6; face++)
		{
			if (Rules::Select(rule, Rules::Face(face), {3, 5, -2}) != weightedExpected[face])
			{
				std::cerr << "Random weight mismatch " << face << ": " << Rules::Select(rule, Rules::Face(face), {3, 5, -2}) << "\n";
				return false;
			}
		}
		rule.isLinked = true;
		const int linkedExpected[6] = {1, 2, 1, 2, 2, 1};
		for (int face = 0; face < 6; face++)
		{
			if (Rules::Select(rule, Rules::Face(face), {3, 10, -2}, {}, Rules::Axis::Y, {}, 4) != linkedExpected[face] ||
				Rules::Select(rule, Rules::Face(face), {3, 10, -2}) != -1)
			{
				std::cerr << "Random linked mismatch " << face << ": " << Rules::Select(rule, Rules::Face(face), {3, 10, -2}, {}, Rules::Axis::Y, {}, 4) << "\n";
				return false;
			}
		}
		return true;
	}

	// Creates a selectable rule without I/O for exhaustive geometry-independent topology checks.
	Rules::Rule SelectionRule(Rules::Method method, int tileCount)
	{
		Rules::Rule rule;
		rule.method = method;
		for (int tile = 0; tile < tileCount; tile++)
		{
			rule.tiles.append(QString::number(tile));
		}
		return rule;
	}

	// Checks the reference repeat orientation on all six faces, including negative and extreme positions.
	bool CheckRepeat()
	{
		Rules::Rule rule = SelectionRule(Rules::Method::Repeat, 6);
		rule.width = 3;
		rule.height = 2;
		const Position positions[] = {{2, 5, 3}, {-2, -5, -3}, {0, 0, 0},
			{std::numeric_limits<qint64>::min(), std::numeric_limits<qint64>::max(), 0}};
		// Expected Minecraft face order: down, up, north, south, west, east.
		const int expected[4][6] = {{2, 5, 3, 5, 3, 5}, {1, 4, 4, 4, 3, 5}, {3, 0, 2, 0, 0, 2}, {4, 1, 4, 4, 3, 5}};
		for (int positionIndex = 0; positionIndex < 4; positionIndex++)
		{
			for (int side = 0; side < 6; side++)
			{
				int selected = Rules::Select(rule, Rules::Face(side), positions[positionIndex]);
				if (selected != expected[positionIndex][side])
				{
					std::cerr << "CTM repeat orientation failed at position " << positionIndex << ", face " << side << ".\n";
					return false;
				}
			}
		}
		rule.faces = 60;
		return Rules::Select(rule, Rules::Face::Up, {0, 0, 0}) == -1 &&
			Rules::Select(rule, Rules::Face::North, {0, 0, 0}) == 2;
	}

	// Verifies world neighbor directions, strip endpoints, pillar axes, and rotated face restrictions.
	bool CheckStrips()
	{
		Rules::Rule horizontal = SelectionRule(Rules::Method::Horizontal, 4);
		Rules::Rule vertical = SelectionRule(Rules::Method::Vertical, 4);
		// A neighbor physically west connects the left side of south/up/down, and the right side of north.
		auto isWest = [](const Position& offset)
		{
			return offset == Position({-1, 0, 0});
		};
		const int westExpected[6] = {2, 2, 0, 2, 3, 3};
		for (int side = 0; side < 6; side++)
		{
			if (Rules::Select(horizontal, Rules::Face(side), {0, 0, 0}, isWest) != westExpected[side])
			{
				std::cerr << "CTM horizontal endpoint orientation failed.\n";
				return false;
			}
		}
		// A full strip reaches the middle tile; an isolated block reaches the isolated tile.
		auto isEveryNeighbor = [](const Position&)
		{
			return true;
		};
		auto isNoNeighbor = [](const Position&)
		{
			return false;
		};
		if (Rules::Select(horizontal, Rules::Face::East, {0, 0, 0}, isEveryNeighbor) != 1 ||
			Rules::Select(horizontal, Rules::Face::East, {0, 0, 0}, isNoNeighbor) != 3 ||
			Rules::Select(horizontal, Rules::Face::East, {0, 0, 0}) != -1)
		{
			return false;
		}
		// For X-axis pillars, a west neighbor is below in the vertical texture strip on the north face.
		if (Rules::Select(vertical, Rules::Face::North, {0, 0, 0}, isWest, Rules::Axis::X) != 2 ||
			Rules::Select(vertical, Rules::Face::North, {0, 0, 0}, isWest, Rules::Axis::Y) != 3)
		{
			return false;
		}
		horizontal.faces = 1;
		return Rules::Select(horizontal, Rules::Face::East, {0, 0, 0}, isNoNeighbor, Rules::Axis::X) == 3 &&
			Rules::Select(horizontal, Rules::Face::Down, {0, 0, 0}, isNoNeighbor, Rules::Axis::X) == -1;
	}

	// Compares combined strips/top against unchanged Java methods, including sprite identity and source-icon fallback.
	bool CheckCombinedStripsAndTop()
	{
		const Rules::Method methods[] = {Rules::Method::HorizontalVertical, Rules::Method::VerticalHorizontal, Rules::Method::Top};
		// Reference SHA256: 1db4a369d5a8022c1cab1ac95ae7a599702bea2d590b8cb5cd362879aaae4c7d.
		// Each digest covers axes Y/Z/X, all six faces, and 64 physical-neighbor masks in that order.
		const QByteArray expectedDigests[3][4] = {
			{"51385ffc4895fe3fee6b4981a9938bb210f1ff6d836e93bae509f14919574e8c",
			 "b22f42855b7c92db7b1db6183a87dbc43c741a139bd1be8e86a4499ea34716e4",
			 "f467744a25623de062cd6430563a4cbe190f6674023310d7e5cec0840d03ed0f",
			 "91ddf5c6950b744ed06eec6367076f11967cafdc0f78570dc3c66c3189a0b36f"},
			{"0937898b6f5623fe35d6f5bd592367de6895cac11b4f4a54f10ca0a4e0a5be1e",
			 "ded0445c61898a0780a29f13e519a9ebb328b225692941afc809975a09b0d18e",
			 "82637bccf2cc198722c11973d0c50c5394e4ec9f2a8baa8ddab15eb2224972d5",
			 "29424c5a72939cd695d84144e13f4d788f1eb861849cf427bc5dec9c754a7488"},
			{"683e51be1b19c9c07154c30b7e3658ee1e6aeebd87cb97d851315e6c52d23388",
			 "683e51be1b19c9c07154c30b7e3658ee1e6aeebd87cb97d851315e6c52d23388",
			 "683e51be1b19c9c07154c30b7e3658ee1e6aeebd87cb97d851315e6c52d23388",
			 "683e51be1b19c9c07154c30b7e3658ee1e6aeebd87cb97d851315e6c52d23388"}
		};
		const Position physicalNeighbors[] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
		for (int method = 0; method < 3; method++)
		{
			for (int scenario = 0; scenario < 4; scenario++)
			{
				Rules::Rule rule = SelectionRule(methods[method], method == 2 ? 1 : 7);
				QString originalTile;
				if (method < 2 && scenario == 1)
				{
					rule.tiles[3] = rule.tiles[0];
				}
				else if (method < 2 && scenario == 2)
				{
					rule.tiles[1] = rule.tiles[0];
				}
				else if (scenario == 3)
				{
					originalTile = rule.tiles[0];
				}
				QByteArray selections;
				for (int axis = 0; axis < 3; axis++)
				{
					for (int side = 0; side < 6; side++)
					{
						for (int topology = 0; topology < 64; topology++)
						{
							// Use physical world offsets independently of the production orientation tables.
							auto isConnected = [&](const Position& offset)
							{
								for (int neighbor = 0; neighbor < 6; neighbor++)
								{
									if (offset == physicalNeighbors[neighbor])
									{
										return (topology & (1 << neighbor)) != 0;
									}
								}
								return false;
							};
							int tile = Rules::Select(rule, Rules::Face(side), {0, 0, 0}, isConnected, Rules::Axis(axis), originalTile);
							if (tile < -1 || tile >= rule.tiles.size())
							{
								return false;
							}
							int identity = tile < 0 ? -1 : rule.tiles[tile].toInt();
							selections.append(static_cast<char>(identity + 1));
						}
					}
				}
				QByteArray digest = QCryptographicHash::hash(selections, QCryptographicHash::Sha256).toHex();
				if (digest != expectedDigests[method][scenario])
				{
					std::cerr << "CTM combined/top reference mismatch: method " << method << ", scenario " << scenario <<
						", digest " << digest.constData() << '\n';
					return false;
				}
			}
		}
		return true;
	}

	// Compares every face's eight-neighbor topologies with digests generated from the supplied Java reference.
	bool CheckCtmTopologies()
	{
		Rules::Rule rule = SelectionRule(Rules::Method::Ctm, 47);
		// Reference: net/optifine/ConnectedTextures.java in the user's 1.20.1 HD U I6 RAR.
		// Source SHA256: 1db4a369d5a8022c1cab1ac95ae7a599702bea2d590b8cb5cd362879aaae4c7d.
		// The hashes include the original face-specific neighbor offsets as well as its 47-tile lookup.
		const QByteArray expectedDigests[6] = {
			"5f5bfc12da16cf35dba62418e8a5ad73ccefee4894dacd8ae6dcbd8b8de0da4e",
			"f4eef3e6398c1da6ca2cc406baf4856d85cc6adb8f1b266ae73de12bb093f8af",
			"f1e742df702021dd363cf23a603f23a17dfb6f4ec13ea8064f2f79fb88d0bc63",
			"5f5bfc12da16cf35dba62418e8a5ad73ccefee4894dacd8ae6dcbd8b8de0da4e",
			"5f5bfc12da16cf35dba62418e8a5ad73ccefee4894dacd8ae6dcbd8b8de0da4e",
			"f1e742df702021dd363cf23a603f23a17dfb6f4ec13ea8064f2f79fb88d0bc63"
		};
		for (int side = 0; side < 6; side++)
		{
			QVector<Position> offsets;
			// Enumerate a physical 3x3 world grid, independently of the selector's visual left/right tables.
			for (int row = -1; row <= 1; row++)
			{
				for (int column = -1; column <= 1; column++)
				{
					if (row == 0 && column == 0)
					{
						continue;
					}
					if (side < 2)
					{
						offsets.append({column, 0, row});
					}
					else if (side < 4)
					{
						offsets.append({column, row, 0});
					}
					else
					{
						offsets.append({0, row, column});
					}
				}
			}
			QByteArray selectedTiles;
			QSet<int> reachableTiles;
			for (int topology = 0; topology < 256; topology++)
			{
				// Bits identify actual matching world neighbors; missing inner corners are derived by production code.
				auto isConnected = [&](const Position& offset)
				{
					int neighbor = offsets.indexOf(offset);
					return neighbor >= 0 && (topology & (1 << neighbor)) != 0;
				};
				int tile = Rules::Select(rule, Rules::Face(side), {0, 0, 0}, isConnected);
				if (tile < 0 || tile >= 47)
				{
					return false;
				}
				reachableTiles.insert(tile);
				selectedTiles.append(static_cast<char>(tile));
			}
			QByteArray digest = QCryptographicHash::hash(selectedTiles, QCryptographicHash::Sha256).toHex();
			if (digest != expectedDigests[side] || reachableTiles.size() != 47)
			{
				std::cerr << "CTM face " << side << " differs from the OptiFine Java reference: " << digest.constData() << '\n';
				return false;
			}
		}
		// A west neighbor has opposite visual handedness when looking at north versus south.
		auto isWest = [](const Position& offset)
		{
			return offset == Position({-1, 0, 0});
		};
		const int expected[6] = {3, 3, 1, 3, 0, 0};
		for (int side = 0; side < 6; side++)
		{
			if (Rules::Select(rule, Rules::Face(side), {0, 0, 0}, isWest) != expected[side])
			{
				return false;
			}
		}
		// A plane of matching blocks in front suppresses every border when inner seams are enabled.
		auto isEveryNeighbor = [](const Position&)
		{
			return true;
		};
		if (Rules::Select(rule, Rules::Face::South, {0, 0, 0}, isEveryNeighbor) != 26)
		{
			return false;
		}
		rule.hasInnerSeams = true;
		return Rules::Select(rule, Rules::Face::South, {0, 0, 0}, isEveryNeighbor) == 0;
	}
}

// Runs the native CTM rule/selector checks; temporary pack images and properties are removed on return.
bool RunConnectedTextureRulesTests()
{
	if (!CheckDeclarations())
	{
		std::cerr << "Declaration checks failed.\n";
		return false;
	}
	if (!CheckRepeat())
	{
		std::cerr << "Repeat checks failed.\n";
		return false;
	}
	if (!CheckStrips())
	{
		std::cerr << "Strip checks failed.\n";
		return false;
	}
	if (!CheckCombinedStripsAndTop())
	{
		std::cerr << "Combined/top checks failed.\n";
		return false;
	}
	if (!CheckRandom())
	{
		std::cerr << "Random checks failed.\n";
		return false;
	}
	if (!CheckCtmTopologies())
	{
		std::cerr << "CTM topology checks failed.\n";
		return false;
	}
	return true;
}
