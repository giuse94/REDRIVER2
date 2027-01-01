#include "driver2.h"

#ifdef FEAT_NAVIGATOR

#include "navigator.h"
#include "navgraph.h"
#include "navshortcuts.h"
#include "camera.h"
#include "dr2roads.h"
#include "mission.h"
#include "overmap.h"
#include "players.h"
#include "pres.h"
#include "system.h"

#include <math.h>

// Minimap navigator: shortest road route from the player to the mission target,
// but a slightly longer one is better if it has less turns.
//
// Every road (straight or curve) has two ends, and each end is a graph node:
//	end 0 - connected through ConnectIdx[0] and [1]
//	end 1 - connected through ConnectIdx[2] and [3]
// Position along the road goes from 0 (at end 1) to road length (at end 0).
//
// Off-road shortcuts start and end somewhere on the roads. Every such place has two nodes, one for
// each driving direction, so turns to the shortcut and back to the road have the right cost:
//	direction 0 - along the road
//	direction 1 - back
//
// This code must only read the game state, otherwise it would break replays.

#define NAV_MAX_EDGES		24576
#define NAV_MAX_POINTS		4096
#define NAV_MAX_HEAP		(NAV_MAX_EDGES + NAV_MAX_NODES * 4)

#define NAV_REPLAN_FRAMES	15			// don't search more often than twice a second
#define NAV_MOVE_TOLERANCE	2048.0f		// about one minimap pixel

// extra route cost every time it leaves the road, so it doesn't do it to save just few meters
#define NAV_OFFROAD_COST	(20.0f * NAV_UNITS_PER_METER)

// player is still on the shortcut if it's not farther than that
#define NAV_SHORTCUT_DISTANCE	(10.0f * NAV_UNITS_PER_METER)

#define NAV_LINE_EXTRA		0.5f		// line thickness is 1 pixel plus this, up to 1
#define NAV_TEXT_SCALE		0.7f		// size of the distance text, 1 is the normal game font

#define NAV_FRAMES_PER_SEC	30
#define NAV_MIN_SPEED		5.0f		// units per frame, about 1 meter per second
#define NAV_MAX_SPEED		1000.0f		// can't be that fast, the player was moved to another place
#define NAV_SPEED_FRAMES	(NAV_FRAMES_PER_SEC * 8)	// speed is averaged over this time
#define NAV_STOP_FRAMES		(NAV_FRAMES_PER_SEC * 3)	// time is unknown after such a long stop
#define NAV_SYNC_FRAMES		(NAV_FRAMES_PER_SEC * 3)	// how often the countdown is checked
#define NAV_TIME_STEP		5			// time is shown in steps of so many seconds

#define NAV_PI				3.14159265f
#define NAV_ANGLE(a)		((a) * (NAV_PI / 2048.0f))
#define NAV_CURVE_STEP		(NAV_PI / 16.0f)

struct NAV_EDGE
{
	int node;
	int next;
	float cost;
};

// place on the road where the shortcut starts or ends. Its index is shortcut * 2 + end
struct NAV_EXIT
{
	float along;
	float turnCost[2];	// from each driving direction to the shortcut
	int next, prev;		// other exits of the same road, sorted by along
};

struct NAV_HEAP_ENTRY
{
	int node;
	float cost;
};

struct NAV_POINT
{
	float x, z;
	int road;			// road between the previous point and this one. -1 is a junction
};

// how the world is shown on the minimap or on the fullscreen map
struct NAV_VIEW
{
	float x, y;			// player position on the screen
	float cs, sn;
	float scale;
	float minX, maxX;
	float minY, maxY;
	int fullscreen;
};

int gNavigator = 0;
int gNavigatorOffRoad = 0;

NAV_ROAD navRoads[NAV_MAX_ROADS + NAV_MAX_SHORTCUTS];
int navNumRoads = 0;
int navNumLinkedShortcuts = 0;
static int navGraphState = 0;			// 0 = not built, 1 = ready, -1 = failed

static NAV_EDGE navEdges[NAV_MAX_EDGES];
static int navNumEdges = 0;
static int navFirstEdge[NAV_MAX_ROADS * 2];

static float navCost[NAV_MAX_NODES];
static int navPrevNode[NAV_MAX_NODES];
static int navNodeStack[NAV_MAX_NODES];
static float navMaxCost = NAV_INFINITY;	// limit of the current search
static float navOffRoadCost = 0.0f;		// extra cost of every shortcut in the current search

static int navReached[NAV_MAX_NODES];	// nodes that have costs after the search
static int navNumReached = 0;

static NAV_SHORTCUT* navLinkedShortcuts[NAV_MAX_SHORTCUTS];
static NAV_EXIT navExits[NAV_MAX_SHORTCUTS * 2];
static int navFirstExit[NAV_MAX_ROADS];
static int navLastExit[NAV_MAX_ROADS];

static NAV_HEAP_ENTRY navHeap[NAV_MAX_HEAP];
static int navHeapSize = 0;

static NAV_POINT navPoints[NAV_MAX_POINTS];
static int navNumPoints = 0;

static int navTarget = -1;				// mission target the route leads to
static float navTargetX, navTargetZ;
static int navReplanDelay = 0;

static float navSpeed = 0.0f;			// average player speed in units per frame
static int navSpeedFrames = 0;			// number of averaged frames
static int navStoppedFrames = 0;
static float navLastX, navLastZ;
static int navLastFrame = -1;
static int navLastCar = -1;
static float navTimeLeft = -1.0f;		// in seconds, negative if unknown
static int navSyncDelay = 0;

//-----------------------------------------------------------------------------
// Road geometry

// MIN and MAX are for integers only
float NavMin(float a, float b)
{
	return a < b ? a : b;
}

float NavMax(float a, float b)
{
	return a > b ? a : b;
}

float NavDistance(float x0, float z0, float x1, float z1)
{
	return sqrtf((x1 - x0) * (x1 - x0) + (z1 - z0) * (z1 - z0));
}

void NavPointOnRoad(NAV_ROAD* road, float along, float* x, float* z)
{
	float angle, dist;

	if (road->radius > 0.0f)
	{
		angle = road->angle + along / road->radius;
		dist = road->radius;
	}
	else
	{
		angle = road->angle;
		dist = along - road->length * 0.5f;
	}

	*x = road->x + sinf(angle) * dist;
	*z = road->z + cosf(angle) * dist;
}

static float NavNodeAlong(int node)
{
	return (node & 1) ? 0.0f : navRoads[NAV_NODE_ROAD(node)].length;
}

static void NavNodePos(int node, float* x, float* z)
{
	NavPointOnRoad(&navRoads[NAV_NODE_ROAD(node)], NavNodeAlong(node), x, z);
}

// direction in which the road goes out of its end
static float NavNodeAngle(int node)
{
	NAV_ROAD* road;
	float angle;

	road = &navRoads[NAV_NODE_ROAD(node)];
	angle = road->angle;

	if (road->radius > 0.0f)
	{
		if (node & 1)
			return angle - NAV_PI * 0.5f;

		return angle + road->length / road->radius + NAV_PI * 0.5f;
	}

	return (node & 1) ? angle + NAV_PI : angle;
}

// 0 = straight ahead, 1 = turn, 2 = U-turn
static int NavCountTurns(int fromNode, int toNode)
{
	float angle;

	angle = NavNodeAngle(fromNode) - NavNodeAngle(toNode) - NAV_PI;
	angle = fabsf(atan2f(sinf(angle), cosf(angle)));

	if (angle > NAV_PI * 0.75f)
		return 2;

	return angle > NAV_PI * 0.25f;
}

// finds the closest position on the road and returns how badly it fits.
// Being on the road surface always beats being next to it, then the closest centre line wins
float NavProjectOnRoad(NAV_ROAD* road, float x, float z, float* along)
{
	float dx, dz, px, pz, dist, outside;

	dx = x - road->x;
	dz = z - road->z;

	if (road->radius > 0.0f)
	{
		float angle, span;

		span = road->length / road->radius;
		angle = fmodf(atan2f(dx, dz) - road->angle, NAV_PI * 2.0f);

		if (angle < 0.0f)
			angle += NAV_PI * 2.0f;

		if (angle <= span)
			*along = angle * road->radius;
		else if (angle - span < NAV_PI * 2.0f - angle)
			*along = road->length;
		else
			*along = 0.0f;
	}
	else
	{
		*along = dx * sinf(road->angle) + dz * cosf(road->angle) + road->length * 0.5f;
		*along = NavMax(0.0f, NavMin(road->length, *along));
	}

	NavPointOnRoad(road, *along, &px, &pz);

	dist = NavDistance(x, z, px, pz);
	outside = NavMax(0.0f, dist - road->halfWidth);

	return outside + dist * 0.1f;
}

static int NavFindNearestRoad(float x, float z, float* along)
{
	int i, best;
	float fit, bestFit, roadAlong;

	best = -1;
	bestFit = NAV_INFINITY;

	for (i = 0; i < navNumRoads; i++)
	{
		if (!navRoads[i].linked)
			continue;

		fit = NavProjectOnRoad(&navRoads[i], x, z, &roadAlong);

		if (fit < bestFit)
		{
			bestFit = fit;
			best = i;
			*along = roadAlong;
		}
	}

	return best;
}

//-----------------------------------------------------------------------------
// Road graph

int NavSurfaceToRoad(int surfId)
{
	if (IS_STRAIGHT_SURFACE(surfId))
		return surfId;

	if (IS_CURVED_SURFACE(surfId))
		return NumDriver2Straights + (surfId & 0x1FFF);

	return -1;
}

static int NavRoadToSurface(int road)
{
	if (road < NumDriver2Straights)
		return road;

	return 0x4000 | (road - NumDriver2Straights);
}

static void NavInitRoad(int index)
{
	DRIVER2_ROAD_INFO info;
	NAV_ROAD* road;
	int lanes;

	road = &navRoads[index];
	ClearMem((char*)road, sizeof(NAV_ROAD));

	GetSurfaceRoadInfo(&info, NavRoadToSurface(index));

	lanes = ROAD_LANES_COUNT(&info);

	road->connectIdx = info.ConnectIdx;
	road->halfWidth = lanes * 512.0f;

	if (info.straight)
	{
		road->x = info.straight->Midx;
		road->z = info.straight->Midz;
		road->length = info.straight->length;
		road->angle = NAV_ANGLE(info.straight->angle);
	}
	else
	{
		road->x = info.curve->Midx;
		road->z = info.curve->Midz;
		road->radius = NavMax(512.0f, (u_char)info.curve->inside * 1024.0f + lanes * 512.0f);	// search needs positive lengths
		road->length = NAV_ANGLE((info.curve->end - info.curve->start) & 4095) * road->radius;
		road->angle = NAV_ANGLE(info.curve->start);
	}
}

static int NavAddEdge(int from, int to, float cost)
{
	NAV_EDGE* edge;

	if (navNumEdges >= NAV_MAX_EDGES)
		return 0;

	edge = &navEdges[navNumEdges];
	edge->node = to;
	edge->cost = cost;
	edge->next = navFirstEdge[from];

	navFirstEdge[from] = navNumEdges++;
	return 1;
}

// returns the node of the road which is attached to a given surface
static int NavFindAttachedNode(int road, int surfId, float x, float z)
{
	short* connectIdx;
	int attached0, attached1;
	float x0, z0, x1, z1;

	connectIdx = navRoads[road].connectIdx;

	attached0 = connectIdx[0] == surfId || connectIdx[1] == surfId;
	attached1 = connectIdx[2] == surfId || connectIdx[3] == surfId;

	if (attached0 != attached1)
		return NAV_NODE(road, attached1);

	// both or none, take the closest one
	NavNodePos(NAV_NODE(road, 0), &x0, &z0);
	NavNodePos(NAV_NODE(road, 1), &x1, &z1);

	return NAV_NODE(road, NavDistance(x, z, x1, z1) < NavDistance(x, z, x0, z0));
}

// links are added in both directions, one-way streets are ignored on purpose
static int NavLinkRoads(int node, int road, int viaSurfId)
{
	int other;
	float x0, z0, x1, z1, cost;

	if (road < 0 || road == NAV_NODE_ROAD(node))
		return 1;

	NavNodePos(node, &x0, &z0);
	other = NavFindAttachedNode(road, viaSurfId, x0, z0);
	NavNodePos(other, &x1, &z1);

	cost = NavDistance(x0, z0, x1, z1) + NavCountTurns(node, other) * NAV_TURN_COST;

	return NavAddEdge(node, other, cost) && NavAddEdge(other, node, cost);
}

static int NavLinkNode(int node)
{
	DRIVER2_JUNCTION* junction;
	int i, j, road, surfId;

	road = NAV_NODE_ROAD(node);

	for (i = 0; i < 2; i++)
	{
		surfId = navRoads[road].connectIdx[(node & 1) * 2 + i];

		if (IS_JUNCTION_SURFACE(surfId))
		{
			junction = GET_JUNCTION(surfId);

			for (j = 0; j < 4; j++)
			{
				if (!NavLinkRoads(node, NavSurfaceToRoad(junction->ExitIdx[j]), surfId))
					return 0;
			}
		}
		else if (!NavLinkRoads(node, NavSurfaceToRoad(surfId), NavRoadToSurface(road)))
		{
			return 0;
		}
	}

	return 1;
}

// there are few isolated roads in the cities. Routes can't start or end there,
// so find the biggest group of connected roads and use only them
static void NavFindLinkedRoads(void)
{
	static int group[NAV_MAX_ROADS];
	int i, j, count, bestCount, best, stackSize, road, edge, next;

	for (i = 0; i < navNumRoads; i++)
		group[i] = -1;

	best = -1;
	bestCount = 0;

	for (i = 0; i < navNumRoads; i++)
	{
		if (group[i] != -1)
			continue;

		count = 0;
		stackSize = 0;

		group[i] = i;
		navNodeStack[stackSize++] = i;

		while (stackSize > 0)
		{
			road = navNodeStack[--stackSize];
			count++;

			for (j = 0; j < 2; j++)
			{
				for (edge = navFirstEdge[NAV_NODE(road, j)]; edge != -1; edge = navEdges[edge].next)
				{
					next = NAV_NODE_ROAD(navEdges[edge].node);

					if (group[next] == -1)
					{
						group[next] = i;
						navNodeStack[stackSize++] = next;
					}
				}
			}
		}

		if (count > bestCount)
		{
			bestCount = count;
			best = i;
		}
	}

	for (i = 0; i < navNumRoads; i++)
		navRoads[i].linked = group[i] == best;
}

int NavBuildGraph(void)
{
	int i;

	navNumEdges = 0;
	navNumLinkedShortcuts = 0;
	navNumRoads = NumDriver2Straights + NumDriver2Curves;

	if (navNumRoads <= 0 || navNumRoads > NAV_MAX_ROADS)
	{
		printWarning("Navigator: unsupported number of roads (%d)\n", navNumRoads);
		return 0;
	}

	for (i = 0; i < navNumRoads; i++)
	{
		NavInitRoad(i);
		navFirstExit[i] = -1;
		navLastExit[i] = -1;
	}

	for (i = 0; i < navNumRoads * 2; i++)
		navFirstEdge[i] = -1;

	for (i = 0; i < NAV_MAX_NODES; i++)
		navCost[i] = NAV_INFINITY;

	navNumReached = 0;

	for (i = 0; i < navNumRoads * 2; i++)
	{
		if (!NavLinkNode(i))
		{
			printWarning("Navigator: too many road links\n");
			return 0;
		}
	}

	NavFindLinkedRoads();

	return 1;
}

static int NavExitNode(int exit, int direction)
{
	return (navNumRoads + exit) * 2 + direction;
}

// exit of the shortcut, or -1 if it's an end of the road
static int NavNodeExit(int node)
{
	return node < navNumRoads * 2 ? -1 : node / 2 - navNumRoads;
}

static NAV_SHORTCUT* NavExitShortcut(int exit)
{
	return navLinkedShortcuts[exit / 2];
}

// cost of the turn from the road to the given direction. It's the same as on the roads, but smooth: up to
// 45 degrees it's not a turn, so cutting a corner is never worse than the corner
float NavGetShortcutTurns(int road, float along, float dirX, float dirZ)
{
	float angle, turn;

	angle = navRoads[road].angle;

	if (navRoads[road].radius > 0.0f)
		angle += along / navRoads[road].radius + NAV_PI * 0.5f;

	turn = fabsf(atan2f(dirX * cosf(angle) - dirZ * sinf(angle), dirX * sinf(angle) + dirZ * cosf(angle)));

	return NavMax(0.0f, turn / (NAV_PI * 0.25f) - 1.0f) * NAV_TURN_COST;
}

// adds the shortcut to the graph
int NavLinkShortcut(NAV_SHORTCUT* shortcut, NAV_SHORTCUT_POINT* points)
{
	NAV_ROAD* road;
	NAV_EXIT* exit;
	NAV_SHORTCUT_POINT* from;
	NAV_SHORTCUT_POINT* to;
	int i, index, next, prev;

	if (navNumLinkedShortcuts >= NAV_MAX_SHORTCUTS)
		return 0;

	road = &navRoads[navNumRoads + navNumLinkedShortcuts];
	ClearMem((char*)road, sizeof(NAV_ROAD));
	road->length = NavMax(1.0f, shortcut->length);
	road->linked = 1;

	for (i = 0; i < 2; i++)
	{
		index = navNumLinkedShortcuts * 2 + i;
		exit = &navExits[index];

		from = &points[i == 0 ? 0 : shortcut->numPoints - 1];
		to = i == 0 ? from + 1 : from - 1;

		exit->along = shortcut->along[i];
		exit->turnCost[0] = NavGetShortcutTurns(shortcut->road[i], exit->along, to->x - from->x, to->z - from->z);
		exit->turnCost[1] = NavGetShortcutTurns(shortcut->road[i], exit->along, from->x - to->x, from->z - to->z);

		prev = -1;
		next = navFirstExit[shortcut->road[i]];

		while (next != -1 && navExits[next].along < exit->along)
		{
			prev = next;
			next = navExits[next].next;
		}

		exit->prev = prev;
		exit->next = next;

		if (prev != -1)
			navExits[prev].next = index;
		else
			navFirstExit[shortcut->road[i]] = index;

		if (next != -1)
			navExits[next].prev = index;
		else
			navLastExit[shortcut->road[i]] = index;
	}

	navLinkedShortcuts[navNumLinkedShortcuts++] = shortcut;

	return 1;
}

//-----------------------------------------------------------------------------
// Route search

static void NavHeapPush(int node, float cost)
{
	int i, parent;

	if (navHeapSize >= NAV_MAX_HEAP)
		return;

	i = navHeapSize++;

	while (i > 0)
	{
		parent = (i - 1) / 2;

		if (navHeap[parent].cost <= cost)
			break;

		navHeap[i] = navHeap[parent];
		i = parent;
	}

	navHeap[i].node = node;
	navHeap[i].cost = cost;
}

static NAV_HEAP_ENTRY NavHeapPop(void)
{
	NAV_HEAP_ENTRY top, last;
	int i, child;

	top = navHeap[0];
	last = navHeap[--navHeapSize];
	i = 0;

	while ((child = i * 2 + 1) < navHeapSize)
	{
		if (child + 1 < navHeapSize && navHeap[child + 1].cost < navHeap[child].cost)
			child++;

		if (last.cost <= navHeap[child].cost)
			break;

		navHeap[i] = navHeap[child];
		i = child;
	}

	navHeap[i] = last;

	return top;
}

static void NavReachNode(int node, int prevNode, float cost)
{
	if (cost >= navCost[node] || cost > navMaxCost)
		return;

	if (navCost[node] == NAV_INFINITY)
		navReached[navNumReached++] = node;

	navCost[node] = cost;
	navPrevNode[node] = prevNode;

	NavHeapPush(node, cost);
}

// finds exits of the shortcuts next to the place on the road, in both directions
static void NavFindExits(int road, float along, int* next, int* prev)
{
	*prev = -1;
	*next = navFirstExit[road];

	while (*next != -1 && navExits[*next].along < along)
	{
		*prev = *next;
		*next = navExits[*next].next;
	}
}

// leaves the shortcut at its end
static void NavReachExit(int exit, int prevNode, float cost)
{
	NavReachNode(NavExitNode(exit, 0), prevNode, cost + navExits[exit].turnCost[1]);
	NavReachNode(NavExitNode(exit, 1), prevNode, cost + navExits[exit].turnCost[0]);
}

// goes from the end of the road or from the exit
static void NavReachNextNodes(int node, float cost)
{
	NAV_EXIT* exit;
	int index, road, edge, direction, next;

	index = NavNodeExit(node);

	if (index == -1)
	{
		road = NAV_NODE_ROAD(node);

		// drive to the other end of the road
		NavReachNode(node ^ 1, node, cost + navRoads[road].length);

		// or to the first shortcut
		if (node & 1)
		{
			if (navFirstExit[road] != -1)
				NavReachNode(NavExitNode(navFirstExit[road], 0), node, cost + navExits[navFirstExit[road]].along);
		}
		else if (navLastExit[road] != -1)
		{
			NavReachNode(NavExitNode(navLastExit[road], 1), node, cost + navRoads[road].length - navExits[navLastExit[road]].along);
		}

		// or go to the next one
		for (edge = navFirstEdge[node]; edge != -1; edge = navEdges[edge].next)
			NavReachNode(navEdges[edge].node, node, cost + navEdges[edge].cost);

		return;
	}

	exit = &navExits[index];
	direction = node & 1;
	road = NavExitShortcut(index)->road[index & 1];
	next = direction == 0 ? exit->next : exit->prev;

	// stay on the road
	if (next != -1)
		NavReachNode(NavExitNode(next, direction), node, cost + fabsf(navExits[next].along - exit->along));
	else
		NavReachNode(NAV_NODE(road, direction), node, cost + fabsf(NavNodeAlong(NAV_NODE(road, direction)) - exit->along));

	// or turn to the shortcut
	NavReachExit(index ^ 1, node, cost + exit->turnCost[direction] + navRoads[navNumRoads + index / 2].length + navOffRoadCost);
}

// Dijkstra's algorithm, gets costs of all nodes.
// Any road can be used, even if AI traffic avoids it (raised Chicago bridges, for example).
// Nodes farther than maxCost are not reached. offRoadCost is added for every shortcut on the way
void NavSearch(NAV_PLACE* start, float maxCost, float offRoadCost)
{
	NAV_HEAP_ENTRY entry;
	float x, z;
	int i, exitRoad, node, next, prev;

	navMaxCost = maxCost;
	navOffRoadCost = offRoadCost;

	for (i = 0; i < navNumReached; i++)
		navCost[navReached[i]] = NAV_INFINITY;

	navNumReached = 0;
	navHeapSize = 0;

	if (start->road >= navNumRoads)
	{
		// already on the shortcut
		next = (start->road - navNumRoads) * 2;

		NavReachExit(next, -1, navRoads[start->road].length - start->along);
		NavReachExit(next + 1, -1, start->along);
	}
	else if (start->road != -1)
	{
		NavReachNode(NAV_NODE(start->road, 0), -1, navRoads[start->road].length - start->along);
		NavReachNode(NAV_NODE(start->road, 1), -1, start->along);

		NavFindExits(start->road, start->along, &next, &prev);

		if (next != -1)
			NavReachNode(NavExitNode(next, 0), -1, navExits[next].along - start->along);

		if (prev != -1)
			NavReachNode(NavExitNode(prev, 1), -1, start->along - navExits[prev].along);
	}
	else
	{
		for (i = 0; i < 4; i++)
		{
			exitRoad = NavSurfaceToRoad(start->junction->ExitIdx[i]);

			if (exitRoad == -1)
				continue;

			node = NavFindAttachedNode(exitRoad, 0x2000 | (int)(start->junction - Driver2JunctionsPtr), start->x, start->z);
			NavNodePos(node, &x, &z);

			NavReachNode(node, -1, NavDistance(start->x, start->z, x, z));
		}
	}

	while (navHeapSize > 0)
	{
		entry = NavHeapPop();

		// could be already found a better way
		if (entry.cost <= navCost[entry.node])
			NavReachNextNodes(entry.node, entry.cost);
	}
}

// gets cost of the place on the road after the search. node is the last one before it
float NavGetCost(int road, float along, int* node)
{
	float costs[4];
	int nodes[4];
	int i, count, best, next, prev;

	for (i = 0; i < 2; i++)
	{
		nodes[i] = NAV_NODE(road, i);
		costs[i] = fabsf(NavNodeAlong(nodes[i]) - along);
	}

	count = 2;
	NavFindExits(road, along, &next, &prev);

	if (prev != -1)
	{
		nodes[count] = NavExitNode(prev, 0);
		costs[count++] = along - navExits[prev].along;
	}

	if (next != -1)
	{
		nodes[count] = NavExitNode(next, 1);
		costs[count++] = navExits[next].along - along;
	}

	best = 0;

	for (i = 0; i < count; i++)
	{
		costs[i] += navCost[nodes[i]];

		if (costs[i] < costs[best])
			best = i;
	}

	*node = nodes[best];

	return costs[best];
}

// place on the road where the node is
static int NavGetNodePlace(int node, float* along)
{
	int exit;

	exit = NavNodeExit(node);

	if (exit == -1)
	{
		*along = NavNodeAlong(node);
		return NAV_NODE_ROAD(node);
	}

	*along = navExits[exit].along;
	return NavExitShortcut(exit)->road[exit & 1];
}

static void NavAddPoint(float x, float z, int road)
{
	NAV_POINT* point;

	// the rest of a very long route is way outside of the minimap
	if (navNumPoints >= NAV_MAX_POINTS)
		return;

	point = &navPoints[navNumPoints++];
	point->x = x;
	point->z = z;
	point->road = road;
}

// goes from the given position on the shortcut to one of its ends
static void NavAddShortcut(int index, float from, int end)
{
	NAV_SHORTCUT* shortcut;
	NAV_SHORTCUT_POINT* points;
	float position;
	int i, point, lastPoint, direction;

	navRoads[index].onRoute = 1;

	shortcut = navLinkedShortcuts[index - navNumRoads];
	points = &navShortcutPoints[shortcut->firstPoint];

	// points are stored from end 0 to end 1
	lastPoint = shortcut->numPoints - 1;
	direction = end == 1 ? 1 : -1;
	position = end == 1 ? navRoads[index].length : 0.0f;

	for (i = 0; i <= lastPoint; i++)
	{
		point = end == 1 ? i : lastPoint - i;

		if (i > 0)
		{
			position -= NavDistance(points[point].x, points[point].z,
				points[point - direction].x, points[point - direction].z) * direction;
		}

		// skip points behind the start, but not because of rounding
		if ((position - from) * direction <= 1.0f)
			NavAddPoint(points[point].x, points[point].z, index);
	}
}

static void NavAddRoad(int index, float from, float to)
{
	NAV_ROAD* road;
	float x, z;
	int i, steps;

	road = &navRoads[index];
	road->onRoute = 1;

	steps = 1;

	if (road->radius > 0.0f)
		steps += (int)(fabsf(to - from) / (road->radius * NAV_CURVE_STEP));

	for (i = 1; i <= steps; i++)
	{
		NavPointOnRoad(road, from + (to - from) * i / steps, &x, &z);
		NavAddPoint(x, z, index);
	}
}

// makes the route from search results. targetNode is -1 when target is on the same road
static void NavBuildRoute(NAV_PLACE* start, int targetRoad, float targetAlong, int targetNode)
{
	int i, count, node, prevNode, road, prevRoad, exit, prevExit, index;
	float x, z, along, prevAlong;

	NavAddPoint(start->x, start->z, -1);

	if (targetNode == -1)
	{
		NavAddRoad(targetRoad, start->along, targetAlong);
		return;
	}

	count = 0;

	for (node = targetNode; node != -1; node = navPrevNode[node])
		navNodeStack[count++] = node;

	prevNode = -1;
	prevRoad = start->road;
	prevAlong = start->along;

	for (i = count - 1; i >= 0; i--)
	{
		node = navNodeStack[i];
		road = NavGetNodePlace(node, &along);

		exit = NavNodeExit(node);
		prevExit = prevNode == -1 ? -1 : NavNodeExit(prevNode);

		if (prevNode == -1 && start->road >= navNumRoads)
		{
			NavAddShortcut(start->road, start->along, exit & 1);
		}
		else if (exit != -1 && prevExit != -1 && exit == (prevExit ^ 1))
		{
			index = navNumRoads + exit / 2;
			NavAddShortcut(index, exit & 1 ? navRoads[index].length : 0.0f, exit & 1);
		}
		else if (road == prevRoad)
		{
			NavAddRoad(road, prevAlong, along);
		}
		else
		{
			NavNodePos(node, &x, &z);
			NavAddPoint(x, z, -1);
		}

		prevNode = node;
		prevRoad = road;
		prevAlong = along;
	}

	NavAddRoad(targetRoad, prevAlong, targetAlong);
}

//-----------------------------------------------------------------------------
// Targets

// same rules as in DrawOverheadTarget
static int NavGetTargetPos(int index, float* x, float* z)
{
	MS_TARGET* target;
	VECTOR* eventPos;

	target = &MissionTargets[index];

	if (target->type != Target_Point && target->type != Target_Car && target->type != Target_Event)
		return 0;

	if (TargetComplete(target, -1))
		return 0;

	if (!(target->s.target_flags & TARGET_FLAG_VISIBLE_ALLP))
		return 0;

	if (!(target->s.display_flags & (0x10 | 0x40)))
		return 0;

	if (target->type == Target_Event)
	{
		eventPos = *(VECTOR**)&target->s.event.eventPos;

		*x = eventPos->vx;
		*z = eventPos->vz;
	}
	else
	{
		*x = target->s.car.posX;
		*z = target->s.car.posZ;
	}

	return 1;
}

static void NavClearRoute(void)
{
	int i;

	for (i = 0; i < navNumRoads + navNumLinkedShortcuts; i++)
		navRoads[i].onRoute = 0;

	navNumPoints = 0;
	navTarget = -1;
}

static void NavPlanRoute(NAV_PLACE* start)
{
	int i, road, node, keepTarget;
	int bestTarget, bestRoad, bestNode;
	float x, z, along, cost;
	float bestAlong, bestCost, bestX, bestZ;

	keepTarget = navTarget;
	NavClearRoute();

	NavSearch(start, NAV_INFINITY, NAV_OFFROAD_COST);

	bestTarget = -1;
	bestCost = NAV_INFINITY;

	for (i = 0; i < MAX_MISSION_TARGETS; i++)
	{
		if (keepTarget != -1 && i != keepTarget)
			continue;

		if (!NavGetTargetPos(i, &x, &z))
			continue;

		road = NavFindNearestRoad(x, z, &along);

		if (road == -1)
			continue;

		cost = NavGetCost(road, along, &node);

		if (road == start->road && fabsf(along - start->along) <= cost)
		{
			node = -1;
			cost = fabsf(along - start->along);
		}

		if (cost < bestCost)
		{
			bestCost = cost;
			bestTarget = i;
			bestRoad = road;
			bestAlong = along;
			bestNode = node;
			bestX = x;
			bestZ = z;
		}
	}

	if (bestTarget == -1)
		return;

	// another target, get the time again
	if (bestTarget != keepTarget)
		navTimeLeft = -1.0f;

	navTarget = bestTarget;
	navTargetX = bestX;
	navTargetZ = bestZ;

	NavBuildRoute(start, bestRoad, bestAlong, bestNode);
}

//-----------------------------------------------------------------------------
// Route following

// finds the closest shortcut next to the player and returns distance to it
static float NavLocateOnShortcut(NAV_PLACE* place, int onRoute)
{
	NAV_SHORTCUT* shortcut;
	NAV_SHORTCUT_POINT* a;
	NAV_SHORTCUT_POINT* b;
	float playerX, playerZ, dx, dz, t, lenSq, x, z, dist, bestDist, passed, bestPassed;
	int i, j, best;

	playerX = MainPlayer.pos[0];
	playerZ = MainPlayer.pos[2];

	best = -1;
	bestDist = NAV_SHORTCUT_DISTANCE;
	bestPassed = 0.0f;

	for (i = 0; i < navNumLinkedShortcuts; i++)
	{
		if (onRoute && !navRoads[navNumRoads + i].onRoute)
			continue;

		shortcut = navLinkedShortcuts[i];
		passed = 0.0f;

		for (j = 1; j < shortcut->numPoints; j++)
		{
			a = &navShortcutPoints[shortcut->firstPoint + j - 1];
			b = a + 1;

			dx = b->x - a->x;
			dz = b->z - a->z;
			lenSq = dx * dx + dz * dz;
			t = 0.0f;

			if (lenSq > 0.0f)
				t = NavMax(0.0f, NavMin(1.0f, ((playerX - a->x) * dx + (playerZ - a->z) * dz) / lenSq));

			x = a->x + dx * t;
			z = a->z + dz * t;
			dist = NavDistance(playerX, playerZ, x, z);

			if (dist < bestDist)
			{
				best = i;
				bestDist = dist;
				bestPassed = passed + sqrtf(lenSq) * t;
				place->x = x;
				place->z = z;
			}

			passed += sqrtf(lenSq);
		}
	}

	if (best == -1)
		return NAV_INFINITY;

	place->road = navNumRoads + best;
	place->junction = NULL;
	place->along = navRoads[place->road].length * NavMax(0.0f, 1.0f - bestPassed / navRoads[place->road].length);

	return bestDist;
}

static int NavLocatePlayer(NAV_PLACE* place)
{
	NAV_PLACE shortcut;
	float dist, along, x, z;
	int surfId, i, road, linked, onRoute;

	place->x = MainPlayer.pos[0];
	place->z = MainPlayer.pos[2];
	place->along = 0.0f;
	place->junction = NULL;

	surfId = GetSurfaceIndex((VECTOR*)MainPlayer.pos);

	if (IS_JUNCTION_SURFACE(surfId))
	{
		place->road = -1;
		place->junction = GET_JUNCTION(surfId);
		linked = 0;
		onRoute = 0;

		for (i = 0; i < 4; i++)
		{
			road = NavSurfaceToRoad(place->junction->ExitIdx[i]);

			if (road != -1 && navRoads[road].linked)
			{
				linked = 1;
				onRoute |= navRoads[road].onRoute;
			}
		}

		if (linked)
		{
			// the shortcut could go over another road
			if (!onRoute)
				NavLocateOnShortcut(place, 1);

			return 1;
		}
	}

	place->road = NavSurfaceToRoad(surfId);

	if (place->road != -1 && navRoads[place->road].linked)
	{
		NavProjectOnRoad(&navRoads[place->road], place->x, place->z, &place->along);
		dist = NAV_INFINITY;

		if (navRoads[place->road].onRoute)
		{
			NavPointOnRoad(&navRoads[place->road], place->along, &x, &z);
			dist = NavDistance(place->x, place->z, x, z);
		}

		// the player turns to the shortcut, or it goes over another road
		if (NavLocateOnShortcut(&shortcut, 1) < dist)
		{
			*place = shortcut;
			return 1;
		}
	}
	else
	{
		if (NavLocateOnShortcut(place, 1) != NAV_INFINITY)
			return 1;

		place->road = NavFindNearestRoad(place->x, place->z, &place->along);

		// the route could start from a shortcut too
		if ((place->road == -1 || !navRoads[place->road].onRoute) && (dist = NavLocateOnShortcut(&shortcut, 0)) != NAV_INFINITY)
		{
			if (place->road == -1 || dist < NavProjectOnRoad(&navRoads[place->road], place->x, place->z, &along))
			{
				*place = shortcut;
				return 1;
			}
		}
	}

	if (place->road == -1)
		return 0;

	place->junction = NULL;

	// stick to the road
	NavPointOnRoad(&navRoads[place->road], place->along, &place->x, &place->z);

	return 1;
}

// finds the place on the route closest to the player.
// Returns index of the point the player goes to, or -1 if the player has left the route
static int NavFindProgress(NAV_PLACE* place, float* x, float* z)
{
	NAV_POINT* a, * b;
	float dx, dz, px, pz, t, lenSq, dist, bestDist;
	int i, best, road, onRoute;

	if (place->road != -1)
	{
		onRoute = navRoads[place->road].onRoute;
	}
	else
	{
		onRoute = 0;

		for (i = 0; i < 4; i++)
		{
			road = NavSurfaceToRoad(place->junction->ExitIdx[i]);

			if (road != -1 && navRoads[road].onRoute)
				onRoute = 1;
		}
	}

	if (!onRoute)
		return -1;

	best = -1;
	bestDist = NAV_INFINITY;

	for (i = 1; i < navNumPoints; i++)
	{
		a = &navPoints[i - 1];
		b = &navPoints[i];

		// route could go above or below the road where the player is
		if (place->road != -1 && b->road != place->road)
			continue;

		dx = b->x - a->x;
		dz = b->z - a->z;
		lenSq = dx * dx + dz * dz;

		t = 0.0f;

		if (lenSq > 0.0f)
			t = ((place->x - a->x) * dx + (place->z - a->z) * dz) / lenSq;

		t = NavMax(0.0f, NavMin(1.0f, t));

		px = a->x + dx * t;
		pz = a->z + dz * t;

		dist = NavDistance(place->x, place->z, px, pz);

		if (dist < bestDist)
		{
			bestDist = dist;
			best = i;
			*x = px;
			*z = pz;
		}
	}

	// right road, but the route starts or ends elsewhere on it
	if (place->road != -1 && bestDist > NAV_MOVE_TOLERANCE)
		return -1;

	return best;
}

// updates the route. Returns index of the first point to draw, or -1 if there is no route
static int NavUpdate(float* startX, float* startZ)
{
	NAV_PLACE place;
	float x, z;
	int i, progress;

	if (navReplanDelay > 0)
		navReplanDelay--;

	if (navTarget != -1 && !NavGetTargetPos(navTarget, &x, &z))
		NavClearRoute();

	if (navTarget == -1)
	{
		if (navReplanDelay > 0)
			return -1;

		for (i = 0; i < MAX_MISSION_TARGETS; i++)
		{
			if (NavGetTargetPos(i, &x, &z))
				break;
		}

		if (i == MAX_MISSION_TARGETS)
			return -1;
	}

	if (!NavLocatePlayer(&place))
		return -1;

	progress = -1;

	if (navTarget != -1 && NavDistance(x, z, navTargetX, navTargetZ) <= NAV_MOVE_TOLERANCE)
		progress = NavFindProgress(&place, startX, startZ);

	if (progress == -1 && navReplanDelay == 0)
	{
		NavPlanRoute(&place);
		navReplanDelay = NAV_REPLAN_FRAMES;
	}
	else if (progress != -1)
	{
		return progress;
	}

	if (navNumPoints < 2)
		return -1;

	progress = NavFindProgress(&place, startX, startZ);

	if (progress == -1)
	{
		// keep showing the old route until the next search
		*startX = navPoints[0].x;
		*startZ = navPoints[0].z;
		progress = 1;
	}

	return progress;
}

//-----------------------------------------------------------------------------
// Drawing

static int NavClipAxis(float pos, float delta, float min, float max, float* t0, float* t1)
{
	float enter, leave, tmp;

	if (delta == 0.0f)
		return pos >= min && pos <= max;

	enter = (min - pos) / delta;
	leave = (max - pos) / delta;

	if (enter > leave)
	{
		tmp = enter;
		enter = leave;
		leave = tmp;
	}

	*t0 = NavMax(*t0, enter);
	*t1 = NavMin(*t1, leave);

	return *t0 <= *t1;
}

static void NavGetColour(CVECTOR* colour)
{
	if (gTimeOfDay == TIME_NIGHT)
	{
		colour->r = 150;
		colour->g = 110;
	}
	else
	{
		colour->r = 230;
		colour->g = 170;
	}
	colour->b = 0;
}

static void NavDrawLine(NAV_VIEW* view, float x0, float y0, float x1, float y1)
{
	LINE_F2* line;
	CVECTOR colour;
	float dx, dy, t0, t1, ofsX, ofsY;
	int i;

	dx = x1 - x0;
	dy = y1 - y0;
	t0 = 0.0f;
	t1 = 1.0f;

	if (!NavClipAxis(x0, dx, view->minX, view->maxX, &t0, &t1) ||
		!NavClipAxis(y0, dy, view->minY, view->maxY, &t0, &t1))
		return;

	// two overlapping lines make it thicker than 1 pixel
	ofsX = fabsf(dx) <= fabsf(dy) ? NAV_LINE_EXTRA : 0.0f;
	ofsY = NAV_LINE_EXTRA - ofsX;

	NavGetColour(&colour);

	for (i = 0; i < 2; i++)
	{
		line = (LINE_F2*)current->primptr;
		setLineF2(line);

		line->r0 = colour.r;
		line->g0 = colour.g;
		line->b0 = colour.b;

		line->x0 = floorf(x0 + dx * t0 + 0.5f) + ofsX * i;
		line->y0 = floorf(y0 + dy * t0 + 0.5f) + ofsY * i;
		line->x1 = floorf(x0 + dx * t1 + 0.5f) + ofsX * i;
		line->y1 = floorf(y0 + dy * t1 + 0.5f) + ofsY * i;

		if (view->fullscreen)
		{
			// fullscreen map is drawn immediately
			DrawPrim(line);
		}
		else
		{
			addPrim(current->ot + 1, line);
			current->primptr += sizeof(LINE_F2);
		}
	}
}

// same transform as in WorldToOverheadMapPositions, but without rounding
static void NavWorldToMap(NAV_VIEW* view, float worldX, float worldZ, float* x, float* y)
{
	float dx, dz;

	dx = (worldX - MainPlayer.pos[0]) / view->scale;
	dz = (MainPlayer.pos[2] - worldZ) / view->scale;

	*x = view->x + view->cs * dx + view->sn * dz;
	*y = view->y + view->cs * dz - view->sn * dx;

#ifdef FEAT_MODERN_MINIMAP
	if (!view->fullscreen)
		TiltMinimapPoint(x, y);
#endif
}

// draws the route from the given place to the target and returns its length
static float NavDrawRoute(NAV_VIEW* view, int nextPoint, float worldX, float worldZ)
{
	float x0, y0, x1, y1, length;
	int i;

	NavWorldToMap(view, worldX, worldZ, &x0, &y0);
	length = 0.0f;

	for (i = nextPoint; i < navNumPoints; i++)
	{
		NavWorldToMap(view, navPoints[i].x, navPoints[i].z, &x1, &y1);
		NavDrawLine(view, x0, y0, x1, y1);

		length += NavDistance(worldX, worldZ, navPoints[i].x, navPoints[i].z);

		worldX = navPoints[i].x;
		worldZ = navPoints[i].z;
		x0 = x1;
		y0 = y1;
	}

	return length;
}

// gets the speed from the actual movement, so it works for cars and on foot.
// Returns number of frames the player was moving since the last call
static int NavUpdateSpeed(void)
{
	float x, z, speed;
	int frames, valid;

	x = MainPlayer.pos[0];
	z = MainPlayer.pos[2];
	frames = CameraCnt - navLastFrame;

	// game is paused
	if (frames == 0)
		return 0;

	speed = NavDistance(x, z, navLastX, navLastZ) / frames;
	valid = navLastFrame != -1 && frames > 0 && frames < NAV_FRAMES_PER_SEC && speed < NAV_MAX_SPEED;

	navLastX = x;
	navLastZ = z;
	navLastFrame = CameraCnt;

	// speed of the previous car doesn't matter anymore
	if (MainPlayer.playerCarId != navLastCar)
	{
		navLastCar = MainPlayer.playerCarId;
		navSpeedFrames = 0;
		navTimeLeft = -1.0f;
	}

	if (!valid)
		return 0;

	// stops are not a part of average speed
	if (speed < NAV_MIN_SPEED)
	{
		navStoppedFrames += frames;
		return 0;
	}

	navStoppedFrames = 0;
	navSpeedFrames += frames;

	if (navSpeedFrames > NAV_SPEED_FRAMES)
		navSpeedFrames = NAV_SPEED_FRAMES;

	navSpeed += (speed - navSpeed) * frames / navSpeedFrames;

	return frames;
}

// remaining time goes down like a clock and gets corrected only if it's clearly wrong
static void NavUpdateTime(float distance, int movingFrames)
{
	float estimate;

	if (navStoppedFrames >= NAV_STOP_FRAMES)
		navTimeLeft = -1.0f;

	// need at least one second to know the speed
	if (movingFrames == 0 || navSpeedFrames < NAV_FRAMES_PER_SEC)
		return;

	estimate = distance / navSpeed / NAV_FRAMES_PER_SEC;

	if (navTimeLeft < 0.0f)
	{
		navTimeLeft = estimate;
		navSyncDelay = NAV_SYNC_FRAMES;
		return;
	}

	navTimeLeft = NavMax(0.0f, navTimeLeft - (float)movingFrames / NAV_FRAMES_PER_SEC);
	navSyncDelay -= movingFrames;

	if (navSyncDelay <= 0)
	{
		navSyncDelay = NAV_SYNC_FRAMES;

		if (fabsf(estimate - navTimeLeft) > NavMax(NAV_TIME_STEP, navTimeLeft * 0.2f))
			navTimeLeft = estimate;
	}
}

// prints remaining time and distance above the minimap
static void NavDrawInfo(float routeLength, int movingFrames)
{
	char string[16];
	CVECTOR colour;
	float distance, y;
	int meters, seconds;

	// the target could be off the road, don't show 0 until the player gets there
	distance = NavDistance(MainPlayer.pos[0], MainPlayer.pos[2], navTargetX, navTargetZ);
	distance = NavMax(distance, routeLength);

	meters = (int)(distance / NAV_UNITS_PER_METER);

	if (meters >= 10000)
		sprintf(string, "%d km", meters / 1000);
	else if (meters >= 1000)
		sprintf(string, "%d.%d km", meters / 1000, meters % 1000 / 100);
	else
		sprintf(string, "%d m", meters / 10 * 10);

	// textured polygons are twice as bright, so halve it to match the line
	NavGetColour(&colour);
	SetTextColour(colour.r / 2, colour.g / 2, colour.b / 2);

	// letters stand 14 pixels below the text position
	y = gMapYOffset - 3 - 14 * NAV_TEXT_SCALE;

	PrintStringScaled(string, gMapXOffset + MAP_SIZE_W, y, NAV_TEXT_SCALE, 1);

	NavUpdateTime(distance, movingFrames);

	// round it up, so it's not 0 before the player gets there
	seconds = (int)ceilf(navTimeLeft / NAV_TIME_STEP) * NAV_TIME_STEP;

	if (navTimeLeft >= 0.0f && seconds < 100 * 60)
		sprintf(string, "%d:%02d", seconds / 60, seconds % 60);
	else
		sprintf(string, "-:--");

	PrintStringScaled(string, gMapXOffset, y, NAV_TEXT_SCALE, 0);
}

// call it when the level or mission is (re)started
void NavigatorReset(void)
{
	navGraphState = 0;
	navNumRoads = 0;
	navNumLinkedShortcuts = 0;
	navReplanDelay = 0;

	navSpeed = 0.0f;
	navSpeedFrames = 0;
	navStoppedFrames = 0;
	navLastFrame = -1;
	navTimeLeft = -1.0f;

	NavClearRoute();
}

// adds shortcuts to the road graph. There are none if they are turned off
static int NavLinkShortcuts(void)
{
	int i;

	// they stay in memory when the option is turned off while playing
	if (!gNavigatorOffRoad)
		return 1;

	for (i = 0; i < navNumShortcuts; i++)
	{
		if (!NavLinkShortcut(&navShortcuts[i], &navShortcutPoints[navShortcuts[i].firstPoint]))
		{
			printWarning("Navigator: too many shortcuts\n");
			return NavBuildGraph();
		}
	}

	return 1;
}

static int NavIsReady(void)
{
	if (!gNavigator || !Mission.active)
		return 0;

	if (navGraphState == 0)
		navGraphState = NavBuildGraph() && NavLinkShortcuts() ? 1 : -1;

	return navGraphState == 1;
}

// updates and draws the route on the minimap
void DrawNavigatorRoute(int mapScale)
{
	NAV_VIEW view;
	float x, z, length;
	int nextPoint, movingFrames;

	if (!NavIsReady())
		return;

	movingFrames = NavUpdateSpeed();
	nextPoint = NavUpdate(&x, &z);

	if (nextPoint == -1)
		return;

	view.x = gMapXOffset + MAP_SIZE_W / 2;
	view.y = gMapYOffset + MAP_SIZE_H / 2;
	view.cs = RCOS(MainPlayer.dir) / 4096.0f;
	view.sn = RSIN(MainPlayer.dir) / 4096.0f;
	view.scale = mapScale;
	view.fullscreen = 0;

	// stay inside of the border, one more pixel is for the line thickness
	view.minX = gMapXOffset + 1;
	view.maxX = gMapXOffset + MAP_SIZE_W - 2;
	view.minY = gMapYOffset + 1;
	view.maxY = gMapYOffset + MAP_SIZE_H - 2;

	length = NavDrawRoute(&view, nextPoint, x, z);

	NavDrawInfo(length, movingFrames);
}

// draws the route on the fullscreen map
void DrawNavigatorFullscreenRoute(int mapScale, int direction, int playerX, int playerY)
{
	NAV_VIEW view;
	float x, z;
	int nextPoint;

	if (NumPlayers > 1 || MissionHeader->region != 0 || !NavIsReady())
		return;

	nextPoint = NavUpdate(&x, &z);

	if (nextPoint == -1)
		return;

	view.x = playerX;
	view.y = playerY;
	view.cs = RCOS(direction) / 4096.0f;
	view.sn = RSIN(direction) / 4096.0f;
	view.scale = mapScale;
	view.fullscreen = 1;

	// the screen, including the sides visible on wide displays
	view.minX = -200.0f;
	view.maxX = 520.0f;
	view.minY = -10.0f;
	view.maxY = SCREEN_H + 10.0f;

	NavDrawRoute(&view, nextPoint, x, z);
}

#endif // FEAT_NAVIGATOR
