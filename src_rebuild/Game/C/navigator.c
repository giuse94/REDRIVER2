#include "driver2.h"

#ifdef FEAT_NAVIGATOR

#include "navigator.h"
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
// This code must only read the game state, otherwise it would break replays.

#define NAV_MAX_ROADS		2048		// the biggest city has 930
#define NAV_MAX_NODES		(NAV_MAX_ROADS * 2)
#define NAV_MAX_EDGES		24576
#define NAV_MAX_POINTS		2048

#define NAV_REPLAN_FRAMES	15			// don't search more often than twice a second
#define NAV_MOVE_TOLERANCE	2048.0f		// about one minimap pixel
#define NAV_INFINITY		1.0e30f

#define NAV_LINE_EXTRA		0.5f		// line thickness is 1 pixel plus this, up to 1
#define NAV_TEXT_SCALE		0.7f		// size of the distance text, 1 is the normal game font

// the game has no real units. With this scale cars are about 5.3 meters long,
// lanes are 3.6 meters wide and AI speed limits are 43, 75 and 106 km/h
#define NAV_UNITS_PER_METER	140.0f

// extra route cost of a turn. Without it routes zig-zag through the street grid,
// because all ways between two corners of the grid have the same length
#define NAV_TURN_COST		(25.0f * NAV_UNITS_PER_METER)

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

#define NAV_NODE(road, end)	((road) * 2 + (end))
#define NAV_NODE_ROAD(node)	((node) >> 1)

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

struct NAV_EDGE
{
	int node;
	int next;
	float cost;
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

struct NAV_PLACE
{
	int road;			// -1 if it's a junction
	float along;
	DRIVER2_JUNCTION* junction;
	float x, z;
};

int gNavigator = 0;
int gNavigatorOffRoad = 0;

static NAV_ROAD navRoads[NAV_MAX_ROADS];
static int navNumRoads = 0;
static int navGraphState = 0;			// 0 = not built, 1 = ready, -1 = failed

static NAV_EDGE navEdges[NAV_MAX_EDGES];
static int navNumEdges = 0;
static int navFirstEdge[NAV_MAX_NODES];

static float navCost[NAV_MAX_NODES];
static int navPrevNode[NAV_MAX_NODES];
static int navNodeStack[NAV_MAX_NODES];

static NAV_HEAP_ENTRY navHeap[NAV_MAX_EDGES + 8];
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
static float NavMin(float a, float b)
{
	return a < b ? a : b;
}

static float NavMax(float a, float b)
{
	return a > b ? a : b;
}

static float NavDistance(float x0, float z0, float x1, float z1)
{
	return sqrtf((x1 - x0) * (x1 - x0) + (z1 - z0) * (z1 - z0));
}

static void NavPointOnRoad(NAV_ROAD* road, float along, float* x, float* z)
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
static float NavProjectOnRoad(NAV_ROAD* road, float x, float z, float* along)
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

static int NavSurfaceToRoad(int surfId)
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

static int NavBuildGraph(void)
{
	int i;

	navNumEdges = 0;
	navNumRoads = NumDriver2Straights + NumDriver2Curves;

	if (navNumRoads <= 0 || navNumRoads > NAV_MAX_ROADS)
	{
		printWarning("Navigator: unsupported number of roads (%d)\n", navNumRoads);
		return 0;
	}

	for (i = 0; i < navNumRoads; i++)
		NavInitRoad(i);

	for (i = 0; i < navNumRoads * 2; i++)
		navFirstEdge[i] = -1;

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

//-----------------------------------------------------------------------------
// Route search

static void NavHeapPush(int node, float cost)
{
	int i, parent;

	if (navHeapSize >= NAV_MAX_EDGES + 8)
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
	if (cost >= navCost[node])
		return;

	navCost[node] = cost;
	navPrevNode[node] = prevNode;

	NavHeapPush(node, cost);
}

// Dijkstra's algorithm, gets costs of all nodes.
// Any road can be used, even if AI traffic avoids it (raised Chicago bridges, for example)
// TODO: gNavigatorOffRoad - add off-road links between the roads here
static void NavSearch(NAV_PLACE* start)
{
	NAV_HEAP_ENTRY entry;
	NAV_ROAD* road;
	float x, z;
	int i, exitRoad, node, edge;

	for (i = 0; i < navNumRoads * 2; i++)
	{
		navCost[i] = NAV_INFINITY;
		navPrevNode[i] = -1;
	}

	navHeapSize = 0;

	if (start->road != -1)
	{
		NavReachNode(NAV_NODE(start->road, 0), -1, navRoads[start->road].length - start->along);
		NavReachNode(NAV_NODE(start->road, 1), -1, start->along);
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

		// already found a better way
		if (entry.cost > navCost[entry.node])
			continue;

		// drive to the other end of the road
		road = &navRoads[NAV_NODE_ROAD(entry.node)];
		NavReachNode(entry.node ^ 1, entry.node, entry.cost + road->length);

		// or go to the next one
		for (edge = navFirstEdge[entry.node]; edge != -1; edge = navEdges[edge].next)
			NavReachNode(navEdges[edge].node, entry.node, entry.cost + navEdges[edge].cost);
	}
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
	int i, count, node, prevNode;
	float x, z;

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

	for (i = count - 1; i >= 0; i--)
	{
		node = navNodeStack[i];

		if (prevNode == -1 && start->road != -1)
		{
			NavAddRoad(start->road, start->along, NavNodeAlong(node));
		}
		else if (prevNode != -1 && node == (prevNode ^ 1))
		{
			NavAddRoad(NAV_NODE_ROAD(node), NavNodeAlong(prevNode), NavNodeAlong(node));
		}
		else
		{
			NavNodePos(node, &x, &z);
			NavAddPoint(x, z, -1);
		}

		prevNode = node;
	}

	NavAddRoad(targetRoad, NavNodeAlong(targetNode), targetAlong);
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

	for (i = 0; i < navNumRoads; i++)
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

	NavSearch(start);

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

		node = NAV_NODE(road, 0);
		cost = navCost[node] + navRoads[road].length - along;

		if (navCost[NAV_NODE(road, 1)] + along < cost)
		{
			node = NAV_NODE(road, 1);
			cost = navCost[node] + along;
		}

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

static int NavLocatePlayer(NAV_PLACE* place)
{
	int surfId, i, road;

	place->x = MainPlayer.pos[0];
	place->z = MainPlayer.pos[2];
	place->along = 0.0f;
	place->junction = NULL;

	surfId = GetSurfaceIndex((VECTOR*)MainPlayer.pos);

	if (IS_JUNCTION_SURFACE(surfId))
	{
		place->road = -1;
		place->junction = GET_JUNCTION(surfId);

		for (i = 0; i < 4; i++)
		{
			road = NavSurfaceToRoad(place->junction->ExitIdx[i]);

			if (road != -1 && navRoads[road].linked)
				return 1;
		}
	}

	place->road = NavSurfaceToRoad(surfId);

	if (place->road != -1 && navRoads[place->road].linked)
		NavProjectOnRoad(&navRoads[place->road], place->x, place->z, &place->along);
	else
		place->road = NavFindNearestRoad(place->x, place->z, &place->along);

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
	navReplanDelay = 0;

	navSpeed = 0.0f;
	navSpeedFrames = 0;
	navStoppedFrames = 0;
	navLastFrame = -1;
	navTimeLeft = -1.0f;

	NavClearRoute();
}

static int NavIsReady(void)
{
	if (!gNavigator || !Mission.active)
		return 0;

	if (navGraphState == 0)
		navGraphState = NavBuildGraph() ? 1 : -1;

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
