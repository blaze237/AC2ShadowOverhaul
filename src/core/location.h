// Which of the game's main locations the player is in, for settings that differ between them (the
// water's). Read from the game's memory each frame; LOC_OTHER when it can't tell (the present day,
// menus, loading, or a game build whose memory doesn't match).
#pragma once

namespace core
{

enum GameLocation
{
	LOC_OTHER = 0,
	LOC_FLORENCE,
	LOC_TUSCANY, // San Gimignano and the countryside round it
	LOC_MONTERIGGIONI,
	LOC_ROMAGNA, // Forli
	LOC_VENICE,
	LOC_APENNINES,
	LOC_ROME,
	LOC_COUNT
};

const char* LocationName(int loc); // "Venice"; also the ini section suffix ([Water.Venice])
int Location_Current();            // cheap: call once a frame
bool Location_Available();         // false if the game's memory doesn't hold what the detection reads
// The current world's sea level (World+0xC, m; Venice 7), or -1e5 when unknown (call after Location_Current).
float Location_WaterLevel();

} // namespace core
