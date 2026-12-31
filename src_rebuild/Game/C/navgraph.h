#ifndef NAVGRAPH_H
#define NAVGRAPH_H

#ifdef FEAT_NAVIGATOR

// road graph of the navigator, shared between navigator.c and navshortcuts.c only

#define NAV_MAX_ROADS		2048		// the biggest city has 930
#define NAV_MAX_SHORTCUTS	8192
#define NAV_MAX_NODES		(NAV_MAX_ROADS * 2 + NAV_MAX_SHORTCUTS * 4)

#define NAV_INFINITY		1.0e30f

// the game has no real units. With this scale cars are about 5.3 meters long,
// lanes are 3.6 meters wide and AI speed limits are 43, 75 and 106 km/h
#define NAV_UNITS_PER_METER	140.0f

// extra route cost of a turn. Without it routes zig-zag through the street grid,
// because all ways between two corners of the grid have the same length
#define NAV_TURN_COST		(25.0f * NAV_UNITS_PER_METER)

#define NAV_NODE(road, end)	((road) * 2 + (end))
#define NAV_NODE_ROAD(node)	((node) >> 1)

// shortcuts are placed in the same array right after the roads
struct NAV_ROAD
{
	float x, z;			// middle of the straight or centre of the curve
	float length;
	float halfWidth;
	float angle;		// direction of the straight or start angle of the curve
	float radius;		// 0 if straight
	short* connectIdx;
	char linked;		// belongs to the main road network
	char onRoute;
};

struct NAV_PLACE
{
	int road;			// -1 if it's a junction
	float along;
	DRIVER2_JUNCTION* junction;
	float x, z;
};

// off-road way between two places on the roads. It can be a real shortcut or just a cut corner
struct NAV_SHORTCUT
{
	int road[2];		// end 0 and 1, same as the graph nodes
	float along[2];
	float length;
	int firstPoint;		// points go from end 0 to end 1
	int numPoints;
};

struct NAV_SHORTCUT_POINT
{
	int x, z;
};

extern NAV_ROAD navRoads[NAV_MAX_ROADS + NAV_MAX_SHORTCUTS];
extern int navNumRoads;
extern int navNumLinkedShortcuts;

extern float NavMin(float a, float b);
extern float NavMax(float a, float b);
extern float NavDistance(float x0, float z0, float x1, float z1);

extern void NavPointOnRoad(NAV_ROAD* road, float along, float* x, float* z);
extern float NavProjectOnRoad(NAV_ROAD* road, float x, float z, float* along);
extern int NavSurfaceToRoad(int surfId);

extern int NavBuildGraph(void);
extern int NavLinkShortcut(NAV_SHORTCUT* shortcut, NAV_SHORTCUT_POINT* points);
extern float NavGetShortcutTurns(int road, float along, float dirX, float dirZ);

extern void NavSearch(NAV_PLACE* start, float maxCost, float offRoadCost);
extern float NavGetCost(int road, float along, int* node);

#endif // FEAT_NAVIGATOR

#endif
