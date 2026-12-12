#include "Generated/Scripts.hpp"
#include "ConnectedTextureRules.hpp"

namespace CppProject
{
	// Returns static all-face fixed replacements as an owned GML map, using the shared per-pack rule loader.
	IntType ctm_read_fixed_block_tiles(StringType assetDirectory)
	{
		ConnectedTextureRules packRules;
		packRules.LoadDirectory(assetDirectory.QStr());
		IntType replacements = ds_map_create();
		for (const ConnectedTextureRules::Rule& rule : packRules.Rules())
		{
			// Neighbor-dependent and face-restricted rules require per-draw UV selection before they can render.
			if (!ConnectedTextureRules::IsAtlasReplacement(rule))
			{
				continue;
			}
			for (const QString& texture : rule.matchTiles)
			{
				StringType key(texture);
				if (!ds_map_exists(replacements, key))
				{
					DsMap(replacements)[key] = StringType(rule.tiles.first());
				}
			}
		}
		return replacements;
	}
}
