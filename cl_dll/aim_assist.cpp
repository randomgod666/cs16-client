// Aim assist for cs16-client (FWGS/cs16-client, cl_dll).
// Targets are players only: Counter-Strike has no monsters.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "hud.h"
#include "cl_util.h"
#include "const.h"
#include "cl_entity.h"
#include "entity_state.h"
#include "pmtrace.h"
#include "pm_defs.h"
#include "event_api.h"
#include "usercmd.h"
#include "triangleapi.h"
#include "studio.h"

#include "aim_math.h"
#include "aim_assist.h"

bool CL_IsDead(); // health.cpp

namespace
{
// Upper bound for the entity loop. The engine returns NULL past its own limit.
const int kMaxScanEntities = 1024;

// Capacity of the per-player aim point list (bone point + height points + side points).
const int kMaxPoints = 32;

// Hull bounds relative to the origin, used when the entity state carries none.
// Standing hull is 72 units tall, ducking hull is 36. These are the standard
// GoldSrc player hulls, not measured on your build.
const float kStandMinZ = -36.0f, kStandMaxZ = 36.0f;
const float kDuckMinZ = -18.0f, kDuckMaxZ = 18.0f;

// ---------------------------------------------------------------------------
// BUILD-DEPENDENT INPUTS. kUnsetId is -1 and is never a real id, so "not filled in"
// can be told apart from a real 0 (HITGROUP_GENERIC would be 0).
// ---------------------------------------------------------------------------
const int kUnsetId = -1;

// Hitgroup ids of the player model groups used by aim_bone. Measured from this tree:
// dlls/monsters.h declares HITGROUP_* as an enum (GENERIC 0, HEAD 1, CHEST 2, STOMACH 3, ...),
// not as #defines, and the client does not include that header, so the values are copied here.
// Whether the CS player models really tag their boxes with these numbers is not checked:
// run "aim_debug 1" and look at the hitbox report, or fall back with "aim_bone 0".
const int kHitGroupHead = 1;
const int kHitGroupChest = 2;
const int kHitGroupStomach = 3;

// Weapon classnames the weapon filter treats as "not a gun". Source: the weapon table of
// ReGameDLL_CS (weapon_knife, weapon_c4, weapon_hegrenade, weapon_smokegrenade).
// weapon_flashbang follows the same naming but was not in the part of that table I could
// read. Not yet checked against your client: set aim_debug 1 and switch weapons to see
// the names your HUD reports.
const char *const kNonGunNames[] = { "weapon_knife", "weapon_c4", "weapon_hegrenade", "weapon_smokegrenade", "weapon_flashbang" };
const int kNonGunCount = (int)( sizeof( kNonGunNames ) / sizeof( kNonGunNames[0] ) );

// UNVERIFIED: the usual CS 1.6 pistol classnames. Not read from your tree. Pistols are
// tapped by the triggerbot; a weapon not in this list is held down instead.
const char *const kPistolNames[] = { "weapon_p228", "weapon_glock18", "weapon_usp", "weapon_elite", "weapon_fiveseven", "weapon_deagle" };
const int kPistolCount = (int)( sizeof( kPistolNames ) / sizeof( kPistolNames[0] ) );

// UNVERIFIED: the usual CS 1.6 sniper classnames (scout, AWP, SG550, G3SG1). Not read from
// your tree; aim_debug 1 prints the names your HUD reports.
const char *const kSniperNames[] = { "weapon_scout", "weapon_awp", "weapon_sg550", "weapon_g3sg1" };
const int kSniperCount = (int)( sizeof( kSniperNames ) / sizeof( kSniperNames[0] ) );

// All values are UNCALIBRATED defaults; tune them on the device.
const float kLockHoldTime = 0.5f;   // seconds a sticky lock survives without a refresh
const float kHitboxMaxAge = 0.15f;  // seconds; older bone data is ignored (from the request)
const float kTriggerReach = 8192.0f; // trace length when aim_range is 0 (plausibility bound)
const int kMaxHitboxes = 128;       // plausibility bound on the hitbox count of a model

cvar_t *c_mode;        // 0 off, 1 smooth, 2 snap
cvar_t *c_fov;         // aim cone, degrees from the crosshair
cvar_t *c_range;       // max distance in units, 0 = unlimited
cvar_t *c_speed;       // smooth rate, 1/seconds (higher = faster)
cvar_t *c_maxstep;     // smooth cap, degrees per frame, 0 = none
cvar_t *c_height;      // 0 = feet, 1 = top of the hull
cvar_t *c_teamcheck;   // 1 = only enemy team, 0 = anyone alive
cvar_t *c_visible;     // 1 = require line of sight
cvar_t *c_trigger;     // 1 = only assist while the attack button is held
cvar_t *c_sniper;      // 1 = with a sniper rifle the assist works without holding attack
cvar_t *c_silent;      // 1 = change only the usercmd, not the view
cvar_t *c_recoil;      // 0..2, share of the server recoil punch to cancel
cvar_t *c_multipoint;  // 1 = if the preferred spot is hidden, aim at another visible part of the body
cvar_t *c_near_dist;   // units; targets closer than this get the near settings, 0 = off
cvar_t *c_near_height; // aim_height used at close range (upper/middle torso)
cvar_t *c_near_speed;  // 0..1, multiplier on aim_speed at close range
cvar_t *c_esp;         // 1 = draw boxes on players
cvar_t *c_esp_name;    // 1 = draw names
cvar_t *c_esp_dist;    // 1 = draw distance
cvar_t *c_esp_team;    // 1 = also draw teammates
cvar_t *c_esp_range;   // max distance, 0 = unlimited
cvar_t *c_friction;    // 1 = touch friction on
cvar_t *c_friction_fov;
cvar_t *c_friction_min;
cvar_t *c_weaponfilter; // 1 = aim and triggerbot only act with guns (not knife, grenades, C4)
cvar_t *c_bone;         // 0 hull height, 1 head, 2 chest, 3 stomach (real hitboxes when available)
cvar_t *c_lock;         // 1 = keep the current target until another is clearly closer
cvar_t *c_lock_margin;  // degrees a new target must win by
cvar_t *c_triggerbot;   // 1 = press attack while the shot direction is on an enemy
cvar_t *c_debug;        // 1 = print weapon changes to the console

float g_lookScale = 1.0f;

// Recoil cancel currently added to the player's view (pitch, yaw). It is removed again
// before the next smoothing step, so it never piles up and never lags behind the kick.
float g_viewOff[2] = { 0.0f, 0.0f };

// Server recoil punch in degrees [pitch, yaw, roll], refreshed every rendered frame.
// Bullets leave along view angles + punch (weapon code: v_angle + punchangle).
float g_punch[3] = { 0.0f, 0.0f, 0.0f };

// Sticky target: entity index and client time of the last target found. 0 = none.
int g_lockIndex = 0;
float g_lockTime = 0.0f;

// Triggerbot pistol tap: flips every command while the shot is on an enemy.
int g_triggerPhase = 0;

// Held weapon classname as reported by the HUD. Empty = never supplied.
char g_weaponName[48] = "";

// Latest bone-derived aim points per player: slot 0 head, 1 chest, 2 stomach.
struct HitboxSnapshot
{
	float time;     // client time of the capture
	bool valid[3];
	float pos[3][3];
};
HitboxSnapshot g_hitboxes[MAX_PLAYERS + 1];
bool g_everCaptured = false;

bool g_warnedWeapon = false;
bool g_warnedHitgroup = false;
bool g_warnedBones = false;

void WarnOnce( bool &flag, const char *msg )
{
	if( flag )
		return;
	flag = true;
	gEngfuncs.pfnConsolePrint( msg );
}

float Cv( const cvar_t *c, float fallback )
{
	return ( c && std::isfinite( c->value ) ) ? c->value : fallback;
}

// Traces against other players need the same setup the game's own bullet code uses
// (EV_HLDM_FireBullets in ev_hldm.cpp): predict the players, push the movement state and
// make every player except ourselves solid. Without it a trace can pass straight through a
// player, so line of sight and the triggerbot misjudge. Create one object per scan.
class PlayerTraceScope
{
public:
	explicit PlayerTraceScope( const cl_entity_t *me )
	{
		gEngfuncs.pEventAPI->EV_SetUpPlayerPrediction( false, true );
		gEngfuncs.pEventAPI->EV_PushPMStates();
		gEngfuncs.pEventAPI->EV_SetSolidPlayers( me ? me->index - 1 : -1 );
	}
	~PlayerTraceScope()
	{
		gEngfuncs.pEventAPI->EV_PopPMStates();
	}
	PlayerTraceScope( const PlayerTraceScope & ) = delete;
	PlayerTraceScope &operator=( const PlayerTraceScope & ) = delete;
};

// True when the server told us which team we are on. With no team info (free for all, or the
// team message not received) the team check cannot tell anyone apart, so everyone counts as
// an enemy instead of nobody being targetable.
bool MyTeamKnown( const cl_entity_t *me )
{
	const int t = g_PlayerExtraInfo[me->index].teamnumber;
	return t == TEAM_TERRORIST || t == TEAM_CT;
}

struct Candidate
{
	int index;
	float angles[3];
	float distance;  // angular distance from the crosshair, degrees
	float farBlend;  // 0 = close range settings, 1 = normal settings
};

bool NameInList( const char *name, const char *const *list, int count )
{
	for( int i = 0; i < count; i++ )
	{
		if( std::strcmp( name, list[i] ) == 0 )
			return true;
	}
	return false;
}

// aim_weaponfilter: true when the held weapon may use the aim assist and the triggerbot.
// If the weapon is unknown the filter cannot decide: it stays inactive and says so once.
bool WeaponAllowsAssist()
{
	if( Cv( c_weaponfilter, 1.0f ) == 0.0f )
		return true;
	if( g_weaponName[0] == '\0' )
	{
		WarnOnce( g_warnedWeapon, "aim_weaponfilter: no weapon name received yet (AimAssist_SetWeapon is not wired), filter inactive\n" );
		return true;
	}
	return !NameInList( g_weaponName, kNonGunNames, kNonGunCount );
}

bool WeaponIsPistol()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kPistolNames, kPistolCount );
}

bool WeaponIsSniper()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kSniperNames, kSniperCount );
}

bool HitGroupsConfigured()
{
	return kHitGroupHead != kUnsetId && kHitGroupChest != kUnsetId && kHitGroupStomach != kUnsetId;
}

// Bone-derived aim point for one player, or false if missing, invalid or older than
// kHitboxMaxAge. slot: 0 head, 1 chest, 2 stomach.
bool GetHitboxPoint( int entIndex, int slot, float now, float out[3] )
{
	if( entIndex < 1 || entIndex > MAX_PLAYERS || slot < 0 || slot > 2 )
		return false;
	const HitboxSnapshot &s = g_hitboxes[entIndex];
	if( !s.valid[slot] )
		return false;
	const float age = now - s.time;
	if( !std::isfinite( age ) || age < 0.0f || age > kHitboxMaxAge )
		return false;
	if( !AimMath::IsFinite3( s.pos[slot] ) )
		return false;
	out[0] = s.pos[slot][0];
	out[1] = s.pos[slot][1];
	out[2] = s.pos[slot][2];
	return true;
}

bool GetEyePosition( cl_entity_t *me, float out[3] )
{
	float viewOfs[3] = { 0.0f, 0.0f, 0.0f };
	gEngfuncs.pEventAPI->EV_LocalPlayerViewheight( viewOfs );
	for( int i = 0; i < 3; i++ )
		out[i] = me->origin[i] + viewOfs[i];
	return AimMath::IsFinite3( out );
}

bool IsVisible( const float eye[3], const float point[3], int targetIndex )
{
	pmtrace_t tr;
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( const_cast<float *>( eye ), const_cast<float *>( point ), PM_STUDIO_BOX, -1, &tr );
	if( tr.fraction >= 1.0f )
		return true;
	return gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr ) == targetIndex;
}

// True if ent is a live player the assist may target (team check optional).
bool IsValidTarget( cl_entity_t *me, cl_entity_t *ent, int maxClients, bool teamCheck )
{
	if( !ent || ent == me || ent->index == me->index )
		return false;
	if( ent->index < 1 || ent->index > maxClients || ent->index > MAX_PLAYERS || me->index > MAX_PLAYERS || !ent->player )
		return false;
	if( ent->curstate.messagenum < me->curstate.messagenum ) // stale: not in the latest packet
		return false;
	if( ent->curstate.modelindex == 0 || ( ent->curstate.effects & EF_NODRAW ) )
		return false;
	if( ent->curstate.spectator || ent->curstate.solid == SOLID_NOT )
		return false;

	const extra_player_info_t &info = g_PlayerExtraInfo[ent->index];
	if( info.dead )
		return false;
	const int theirTeam = info.teamnumber;
	if( teamCheck && MyTeamKnown( me ) )
	{
		const int myTeam = g_PlayerExtraInfo[me->index].teamnumber;
		if( theirTeam != TEAM_TERRORIST && theirTeam != TEAM_CT )
			return false; // unassigned or spectator
		if( myTeam == theirTeam )
			return false;
	}
	return true;
}

// Decides whether ent is a usable target.
// Outputs the preferred height (0..1 of the hull), the hull z bounds and the near/far blend.
bool GetAimPoint( cl_entity_t *me, cl_entity_t *ent, int maxClients, const float eye[3], float farHeight, bool teamCheck, float &prefHeight, float &zMin, float &zMax, float &farBlend )
{
	if( !IsValidTarget( me, ent, maxClients, teamCheck ) )
		return false;

	// Blend from the near height to the normal height over a band after near_dist,
	// so the aim point does not jump when an enemy crosses the distance.
	const float nearDist = Cv( c_near_dist, 0.0f );
	farBlend = 1.0f;
	float aimHeight = farHeight;
	if( nearDist > 0.0f )
	{
		const float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1], dz = ent->origin[2] - eye[2];
		const float d = std::sqrt( dx * dx + dy * dy + dz * dz );
		farBlend = AimMath::Clamp( ( d - nearDist ) / ( nearDist * 0.5f ), 0.0f, 1.0f );
		const float nearHeight = AimMath::Clamp( Cv( c_near_height, 0.55f ), 0.0f, 1.0f );
		aimHeight = nearHeight + ( farHeight - nearHeight ) * farBlend;
	}

	zMin = ent->curstate.mins[2];
	zMax = ent->curstate.maxs[2];
	if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
	{
		const bool ducking = ent->curstate.usehull == 1;
		zMin = ducking ? kDuckMinZ : kStandMinZ;
		zMax = ducking ? kDuckMaxZ : kStandMaxZ;
	}
	prefHeight = aimHeight;
	return true;
}

// Fills pts with the points to try on one player, best first: the bone point when there is
// one, then the preferred height, then other heights ordered by how close they are to it,
// then the same heights shifted a little to each side (for a target peeking around a
// corner). With a bone point and multi off, only the bone point is used.
// Returns the number of points.
int BuildAimPoints( const cl_entity_t *ent, const float eye[3], float prefHeight, float zMin, float zMax, bool multi, const float *bonePoint, float pts[][3], int maxPts )
{
	static const float kHeights[] = { 0.88f, 0.78f, 0.68f, 0.55f, 0.42f, 0.28f, 0.12f };
	const int nh = (int)( sizeof( kHeights ) / sizeof( kHeights[0] ) );

	int count = 0;
	if( bonePoint && maxPts > 0 )
	{
		pts[count][0] = bonePoint[0];
		pts[count][1] = bonePoint[1];
		pts[count][2] = bonePoint[2];
		count++;
		if( !multi )
			return count;
	}

	float order[1 + 7];
	int n = 0;
	order[n++] = prefHeight;
	if( multi )
	{
		bool used[7] = { false, false, false, false, false, false, false };
		for( int k = 0; k < nh; k++ )
		{
			int bestJ = -1;
			float bestD = 1000.0f;
			for( int j = 0; j < nh; j++ )
			{
				if( used[j] )
					continue;
				const float d = kHeights[j] > prefHeight ? kHeights[j] - prefHeight : prefHeight - kHeights[j];
				if( d < bestD )
				{
					bestD = d;
					bestJ = j;
				}
			}
			if( bestJ < 0 )
				break;
			used[bestJ] = true;
			if( bestD >= 0.04f ) // skip near duplicates of the preferred height
				order[n++] = kHeights[bestJ];
		}
	}

	for( int k = 0; k < n && count < maxPts; k++ )
	{
		pts[count][0] = ent->origin[0];
		pts[count][1] = ent->origin[1];
		pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
		count++;
	}
	if( multi )
	{
		// Horizontal direction to the target, then the sideways direction.
		float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1];
		const float len = std::sqrt( dx * dx + dy * dy );
		if( len > 1.0f )
		{
			const float sx = dy / len * 7.0f, sy = -dx / len * 7.0f;
			for( int side = -1; side <= 1; side += 2 )
			{
				for( int k = 0; k < n && count < maxPts; k++ )
				{
					pts[count][0] = ent->origin[0] + sx * side;
					pts[count][1] = ent->origin[1] + sy * side;
					pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
					count++;
				}
			}
		}
	}
	return count;
}

// Picks the visible target closest to the crosshair within scanFov. With aim_lock on, the
// previous target is kept unless another one is closer by more than aim_lock_margin.
bool FindBestTarget( cl_entity_t *me, const float eye[3], const float viewAngles[3], float scanFov, Candidate &best )
{
	const int maxClients = gEngfuncs.GetMaxClients();
	const float aimHeight = AimMath::Clamp( Cv( c_height, 0.75f ), 0.0f, 1.0f );
	const bool teamCheck = Cv( c_teamcheck, 1.0f ) != 0.0f;
	const bool needVisible = Cv( c_visible, 1.0f ) != 0.0f;
	const float range = Cv( c_range, 0.0f );
	const float rangeSq = range * range;
	const bool multi = Cv( c_multipoint, 1.0f ) != 0.0f;
	const int boneMode = (int)AimMath::Clamp( Cv( c_bone, 2.0f ), 0.0f, 3.0f );

	const float now = gEngfuncs.GetClientTime();
	const bool lockOn = Cv( c_lock, 1.0f ) != 0.0f;
	const float lockMargin = AimMath::Clamp( Cv( c_lock_margin, 3.0f ), 0.0f, 45.0f );
	const bool lockFresh = now >= g_lockTime && now - g_lockTime < kLockHoldTime;
	const int lockedIndex = ( lockOn && lockFresh ) ? g_lockIndex : 0;
	Candidate locked = {};
	bool lockedFound = false;

	PlayerTraceScope traceScope( me ); // one trace setup for the whole scan

	bool found = false;
	best.distance = scanFov;
	for( int i = 1; i < kMaxScanEntities && i <= maxClients; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		if( !ent )
			break;

		float prefHeight = aimHeight, zMin = 0.0f, zMax = 0.0f;
		float farBlend = 1.0f;
		if( !GetAimPoint( me, ent, maxClients, eye, aimHeight, teamCheck, prefHeight, zMin, zMax, farBlend ) )
			continue;

		float bonePos[3];
		const bool haveBone = boneMode > 0 && GetHitboxPoint( ent->index, boneMode - 1, now, bonePos );
		if( boneMode > 0 && !haveBone && !g_everCaptured )
			WarnOnce( g_warnedBones, "aim_bone: no hitbox data received yet (AimAssist_CaptureHitboxes is not wired), using hull points\n" );

		float pts[kMaxPoints][3];
		const int count = BuildAimPoints( ent, eye, prefHeight, zMin, zMax, multi && needVisible, haveBone ? bonePos : nullptr, pts, kMaxPoints );

		// First point (best first) that is in range, inside the cone and visible.
		for( int k = 0; k < count; k++ )
		{
			const float *point = pts[k];
			if( !AimMath::IsFinite3( point ) )
				continue;
			if( range > 0.0f )
			{
				const float dx = point[0] - eye[0], dy = point[1] - eye[1], dz = point[2] - eye[2];
				if( dx * dx + dy * dy + dz * dz > rangeSq )
					continue;
			}

			float angles[3];
			if( !AimMath::DirectionToAngles( eye, point, angles ) )
				continue;
			const float dist = AimMath::AngularDistance( viewAngles, angles );
			const bool isLocked = ent->index == lockedIndex;
			if( dist >= scanFov || ( dist >= best.distance && !isLocked ) )
				continue;
			if( needVisible && !IsVisible( eye, point, ent->index ) )
				continue;

			Candidate hit;
			hit.index = ent->index;
			hit.angles[0] = angles[0];
			hit.angles[1] = angles[1];
			hit.angles[2] = angles[2];
			hit.distance = dist;
			hit.farBlend = farBlend;
			if( isLocked )
			{
				locked = hit;
				lockedFound = true;
			}
			if( dist < best.distance )
			{
				best = hit;
				found = true;
			}
			break;
		}
	}

	// Sticky target: keep the previous target unless another one is closer to the
	// crosshair by more than the margin.
	if( lockedFound && found && best.index != locked.index && best.distance >= locked.distance - lockMargin )
		best = locked;

	if( found )
	{
		g_lockIndex = best.index;
		g_lockTime = now;
	}
	return found;
}

// Computes the new view angles. Returns true if viewAngles was changed.
// viewAngles is the player's own aim without our recoil cancel; seen is what the player
// actually looks at (view + our cancel). recoilOff receives the new recoil cancel to add on top.
bool ComputeAim( float frametime, int buttons, float viewAngles[3], const float seen[3], float recoilOff[2] )
{
	g_lookScale = 1.0f;
	recoilOff[0] = 0.0f;
	recoilOff[1] = 0.0f;

	const int mode = (int)Cv( c_mode, 0.0f );
	const bool friction = Cv( c_friction, 0.0f ) != 0.0f;
	if( mode <= 0 && !friction )
		return false;
	if( !AimMath::IsFinite3( viewAngles ) )
		return false;

	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !me )
		return false;
	float eye[3];
	if( !GetEyePosition( me, eye ) )
		return false;

	const float aimFov = mode > 0 ? Cv( c_fov, 10.0f ) : 0.0f;
	const float frictionFov = friction ? Cv( c_friction_fov, 12.0f ) : 0.0f;
	const float scanFov = aimFov > frictionFov ? aimFov : frictionFov;
	if( scanFov <= 0.0f )
		return false;

	// What the player actually sees: command angles plus the recoil punch.
	const float crosshair[3] = { seen[0] + g_punch[0], AimMath::NormalizeAngle( seen[1] + g_punch[1] ), 0.0f };

	Candidate best;
	if( !FindBestTarget( me, eye, crosshair, scanFov, best ) )
		return false;

	if( friction )
		g_lookScale = AimMath::FrictionScale( best.distance, frictionFov, Cv( c_friction_min, 0.35f ) );

	if( mode <= 0 || best.distance > aimFov )
		return false;
	if( !WeaponAllowsAssist() ) // touch friction above still works with any weapon
		return false;
	// aim_trigger 1 needs the attack button; aim_sniper 1 lifts that for sniper rifles.
	if( Cv( c_trigger, 1.0f ) != 0.0f && !( buttons & IN_ATTACK ) && !( Cv( c_sniper, 1.0f ) != 0.0f && WeaponIsSniper() ) )
		return false;

	// Bullets and the screen centre both go along view + punch. The view follows the target
	// (smoothed), while the recoil cancel is added on top in full every frame.
	const float recoil = AimMath::Clamp( Cv( c_recoil, 1.0f ), 0.0f, 2.0f );
	recoilOff[0] = -g_punch[0] * recoil;
	recoilOff[1] = -g_punch[1] * recoil;

	if( mode == 2 )
	{
		viewAngles[0] = AimMath::Clamp( best.angles[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
		viewAngles[1] = best.angles[1];
		return true;
	}

	// Close range: weaker pull, so the player keeps control of fast fights.
	const float nearSpeed = AimMath::Clamp( Cv( c_near_speed, 0.5f ), 0.0f, 1.0f );
	const float speedMul = nearSpeed + ( 1.0f - nearSpeed ) * best.farBlend;
	const float rate = Cv( c_speed, 12.0f ) * speedMul;
	const float factor = AimMath::SmoothFactor( rate, frametime );
	float out[3];
	AimMath::StepToward( viewAngles, best.angles, factor, Cv( c_maxstep, 0.0f ), out );
	viewAngles[0] = out[0];
	viewAngles[1] = out[1];
	return true;
}

// Adjusts cmd->viewangles (and the engine view unless aim_silent is set).
void ApplyAim( float frametime, usercmd_s *cmd )
{
	float *cmdAngles = (float *)cmd->viewangles;
	const float original[3] = { cmdAngles[0], cmdAngles[1], cmdAngles[2] };
	const bool silent = Cv( c_silent, 0.0f ) != 0.0f;

	// Take our previous recoil cancel back out, to get the player's own aim.
	float base[3] = { original[0], original[1], original[2] };
	if( !silent )
	{
		base[0] -= g_viewOff[0];
		base[1] = AimMath::NormalizeAngle( base[1] - g_viewOff[1] );
	}
	float aimed[3] = { base[0], base[1], base[2] };
	float recoilOff[2];

	if( !ComputeAim( frametime, cmd->buttons, aimed, original, recoilOff ) )
	{
		// Assist not active: let the leftover cancel fade out instead of snapping back.
		if( !silent && ( g_viewOff[0] * g_viewOff[0] + g_viewOff[1] * g_viewOff[1] > 0.0001f ) )
		{
			const float keep = std::exp( -15.0f * ( frametime > 0.0f ? frametime : 0.0f ) );
			g_viewOff[0] *= keep;
			g_viewOff[1] *= keep;
			const float faded[3] = {
				AimMath::Clamp( base[0] + g_viewOff[0], -AimMath::kMaxPitch, AimMath::kMaxPitch ),
				AimMath::NormalizeAngle( base[1] + g_viewOff[1] ),
				base[2] };
			gEngfuncs.SetViewAngles( const_cast<float *>( faded ) );
			cmdAngles[0] = faded[0];
			cmdAngles[1] = faded[1];
			cmdAngles[2] = faded[2];
		}
		else
		{
			g_viewOff[0] = g_viewOff[1] = 0.0f;
		}
		return;
	}

	const float sent[3] = {
		AimMath::Clamp( aimed[0] + recoilOff[0], -AimMath::kMaxPitch, AimMath::kMaxPitch ),
		AimMath::NormalizeAngle( aimed[1] + recoilOff[1] ),
		aimed[2] };

	if( silent )
	{
		// The player's view stays put, so keep the walking direction the player intended.
		g_viewOff[0] = g_viewOff[1] = 0.0f;
		float fwd, side;
		AimMath::RotateMove( cmd->forwardmove, cmd->sidemove, original[1], sent[1], fwd, side );
		cmd->forwardmove = fwd;
		cmd->sidemove = side;
	}
	else
	{
		g_viewOff[0] = sent[0] - aimed[0];
		g_viewOff[1] = AimMath::NormalizeAngle( sent[1] - aimed[1] );
		gEngfuncs.SetViewAngles( const_cast<float *>( sent ) );
	}

	cmdAngles[0] = sent[0];
	cmdAngles[1] = sent[1];
	cmdAngles[2] = sent[2];
}

// True if a shot from the eye along shotAngles (command angles + recoil punch) hits a valid
// enemy player within aim_range. The trace uses the same studio box flag as IsVisible, so
// it hits the player's box, not the exact model.
bool ShotHitsEnemy( cl_entity_t *me, const float eye[3], const float shotAngles[3] )
{
	const float range = Cv( c_range, 0.0f );
	const float reach = range > 0.0f ? range : kTriggerReach;
	float fwd[3];
	AimMath::AngleToForward( shotAngles, fwd );
	float end[3] = { eye[0] + fwd[0] * reach, eye[1] + fwd[1] * reach, eye[2] + fwd[2] * reach };
	if( !AimMath::IsFinite3( end ) )
		return false;

	pmtrace_t tr;
	PlayerTraceScope traceScope( me );
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( const_cast<float *>( eye ), end, PM_STUDIO_BOX, -1, &tr );
	if( tr.fraction >= 1.0f )
		return false;

	const int maxClients = gEngfuncs.GetMaxClients();
	const int idx = gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr );
	if( idx < 1 || idx > maxClients )
		return false;
	return IsValidTarget( me, gEngfuncs.GetEntityByIndex( idx ), maxClients, Cv( c_teamcheck, 1.0f ) != 0.0f );
}

// aim_triggerbot: sets IN_ATTACK on the command while the shot direction is on an enemy.
// Pistols get the button every other command so they fire one shot per tap.
void ApplyTriggerbot( usercmd_s *cmd )
{
	if( Cv( c_triggerbot, 0.0f ) == 0.0f || !WeaponAllowsAssist() )
	{
		g_triggerPhase = 0;
		return;
	}
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	float eye[3];
	if( !me || !GetEyePosition( me, eye ) )
	{
		g_triggerPhase = 0;
		return;
	}

	const float *cmdAngles = (const float *)cmd->viewangles;
	const float shot[3] = { cmdAngles[0] + g_punch[0], AimMath::NormalizeAngle( cmdAngles[1] + g_punch[1] ), 0.0f };
	if( !AimMath::IsFinite3( shot ) || !ShotHitsEnemy( me, eye, shot ) )
	{
		g_triggerPhase = 0;
		return;
	}

	if( WeaponIsPistol() )
	{
		g_triggerPhase ^= 1;
		if( g_triggerPhase )
			cmd->buttons |= IN_ATTACK;
	}
	else
	{
		cmd->buttons |= IN_ATTACK;
	}
}
} // namespace

void AimAssist_Init()
{
	c_mode = CVAR_CREATE( "aim_mode", "0", FCVAR_ARCHIVE );
	c_fov = CVAR_CREATE( "aim_fov", "10", FCVAR_ARCHIVE );
	c_range = CVAR_CREATE( "aim_range", "0", FCVAR_ARCHIVE );
	c_speed = CVAR_CREATE( "aim_speed", "12", FCVAR_ARCHIVE );
	c_maxstep = CVAR_CREATE( "aim_maxstep", "0", FCVAR_ARCHIVE );
	c_height = CVAR_CREATE( "aim_height", "0.75", FCVAR_ARCHIVE );
	c_teamcheck = CVAR_CREATE( "aim_teamcheck", "1", FCVAR_ARCHIVE );
	c_visible = CVAR_CREATE( "aim_visible", "1", FCVAR_ARCHIVE );
	c_trigger = CVAR_CREATE( "aim_trigger", "1", FCVAR_ARCHIVE );
	c_sniper = CVAR_CREATE( "aim_sniper", "1", FCVAR_ARCHIVE );
	c_silent = CVAR_CREATE( "aim_silent", "0", FCVAR_ARCHIVE );
	c_recoil = CVAR_CREATE( "aim_recoil", "1", FCVAR_ARCHIVE );
	c_multipoint = CVAR_CREATE( "aim_multipoint", "1", FCVAR_ARCHIVE );
	c_near_dist = CVAR_CREATE( "aim_near_dist", "0", FCVAR_ARCHIVE );
	c_near_height = CVAR_CREATE( "aim_near_height", "0.55", FCVAR_ARCHIVE );
	c_near_speed = CVAR_CREATE( "aim_near_speed", "0.5", FCVAR_ARCHIVE );
	c_esp = CVAR_CREATE( "esp", "0", FCVAR_ARCHIVE );
	c_esp_name = CVAR_CREATE( "esp_name", "1", FCVAR_ARCHIVE );
	c_esp_dist = CVAR_CREATE( "esp_dist", "1", FCVAR_ARCHIVE );
	c_esp_team = CVAR_CREATE( "esp_team", "0", FCVAR_ARCHIVE );
	c_esp_range = CVAR_CREATE( "esp_range", "0", FCVAR_ARCHIVE );
	c_friction = CVAR_CREATE( "aim_friction", "0", FCVAR_ARCHIVE );
	c_friction_fov = CVAR_CREATE( "aim_friction_fov", "12", FCVAR_ARCHIVE );
	c_friction_min = CVAR_CREATE( "aim_friction_min", "0.35", FCVAR_ARCHIVE );
	c_weaponfilter = CVAR_CREATE( "aim_weaponfilter", "1", FCVAR_ARCHIVE );
	c_bone = CVAR_CREATE( "aim_bone", "2", FCVAR_ARCHIVE );
	c_lock = CVAR_CREATE( "aim_lock", "1", FCVAR_ARCHIVE );
	c_lock_margin = CVAR_CREATE( "aim_lock_margin", "3", FCVAR_ARCHIVE );
	c_triggerbot = CVAR_CREATE( "aim_triggerbot", "0", FCVAR_ARCHIVE );
	c_debug = CVAR_CREATE( "aim_debug", "0", FCVAR_ARCHIVE );
}

void AimAssist_PostCreateMove( float frametime, int active, usercmd_s *cmd )
{
	g_lookScale = 1.0f;
	if( !active || !cmd || CL_IsDead() || g_iUser1 )
	{
		g_viewOff[0] = g_viewOff[1] = 0.0f;
		g_triggerPhase = 0;
		return;
	}

	ApplyAim( frametime, cmd );
	ApplyTriggerbot( cmd );
}

void AimAssist_SetPunch( const float *punchangle )
{
	for( int i = 0; i < 3; i++ )
	{
		const float v = punchangle ? punchangle[i] : 0.0f;
		g_punch[i] = std::isfinite( v ) ? AimMath::Clamp( v, -45.0f, 45.0f ) : 0.0f;
	}
}

float AimAssist_LookScale()
{
	return g_lookScale;
}

void AimAssist_SetWeapon( const char *classname )
{
	if( !classname || classname[0] == '\0' || std::strlen( classname ) >= sizeof( g_weaponName ) )
	{
		g_weaponName[0] = '\0';
		return;
	}
	if( Cv( c_debug, 0.0f ) != 0.0f && std::strcmp( classname, g_weaponName ) != 0 )
	{
		char text[128];
		snprintf( text, sizeof( text ), "aim: weapon %s (%s)\n", classname, NameInList( classname, kNonGunNames, kNonGunCount ) ? "not a gun" : "gun" );
		gEngfuncs.pfnConsolePrint( text );
	}
	snprintf( g_weaponName, sizeof( g_weaponName ), "%s", classname );
}

// Stores the head, chest and stomach hitbox centres of one player in world space, from the
// bones the studio renderer just computed. boneTransform is MAXSTUDIOBONES matrices of
// 3 x 4 floats (the renderer's bone transform array). Rejects anything implausible.
void AimAssist_CaptureHitboxes( int entIndex, const void *studioHeader, const float *boneTransform )
{
	if( entIndex < 1 || entIndex > MAX_PLAYERS || !studioHeader || !boneTransform )
		return;
	if( !HitGroupsConfigured() )
	{
		WarnOnce( g_warnedHitgroup, "aim_bone: hitgroup ids are not configured (see kHitGroup* in aim_assist.cpp), using hull points\n" );
		return;
	}

	const studiohdr_t *hdr = (const studiohdr_t *)studioHeader;
	if( hdr->numhitboxes <= 0 || hdr->numhitboxes > kMaxHitboxes || hdr->hitboxindex <= 0 )
		return;
	if( hdr->numbones <= 0 || hdr->numbones > MAXSTUDIOBONES )
		return;

	const mstudiobbox_t *boxes = (const mstudiobbox_t *)( (const unsigned char *)hdr + hdr->hitboxindex );

	HitboxSnapshot snap;
	std::memset( &snap, 0, sizeof( snap ) );
	bool any = false;
	for( int i = 0; i < hdr->numhitboxes; i++ )
	{
		const mstudiobbox_t &b = boxes[i];
		int slot = -1;
		if( b.group == kHitGroupHead )
			slot = 0;
		else if( b.group == kHitGroupChest )
			slot = 1;
		else if( b.group == kHitGroupStomach )
			slot = 2;
		if( slot < 0 || snap.valid[slot] )
			continue;
		if( b.bone < 0 || b.bone >= hdr->numbones )
			continue;

		const float cx = ( b.bbmin[0] + b.bbmax[0] ) * 0.5f;
		const float cy = ( b.bbmin[1] + b.bbmax[1] ) * 0.5f;
		const float cz = ( b.bbmin[2] + b.bbmax[2] ) * 0.5f;
		const float *m = boneTransform + b.bone * 12;
		float w[3];
		for( int r = 0; r < 3; r++ )
			w[r] = m[r * 4 + 0] * cx + m[r * 4 + 1] * cy + m[r * 4 + 2] * cz + m[r * 4 + 3];
		if( !AimMath::IsFinite3( w ) )
			continue;

		snap.pos[slot][0] = w[0];
		snap.pos[slot][1] = w[1];
		snap.pos[slot][2] = w[2];
		snap.valid[slot] = true;
		any = true;
	}
	if( !any )
		return;

	snap.time = gEngfuncs.GetClientTime();
	g_hitboxes[entIndex] = snap;
	g_everCaptured = true;
}

// Boxes, names and distance on live players. Called once per HUD redraw.
void AimAssist_DrawESP()
{
	if( Cv( c_esp, 0.0f ) == 0.0f || CL_IsDead() )
		return;
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !me || me->index < 1 || me->index > MAX_PLAYERS )
		return;
	float eye[3];
	if( !GetEyePosition( me, eye ) )
		return;

	const int maxClients = gEngfuncs.GetMaxClients();
	const int myTeam = g_PlayerExtraInfo[me->index].teamnumber;
	const bool showTeam = Cv( c_esp_team, 0.0f ) != 0.0f;
	const bool showName = Cv( c_esp_name, 1.0f ) != 0.0f;
	const bool showDist = Cv( c_esp_dist, 1.0f ) != 0.0f;
	const float range = Cv( c_esp_range, 0.0f );
	const int thick = ScreenHeight >= 900 ? 2 : 1;
	const bool myTeamKnown = MyTeamKnown( me );

	PlayerTraceScope traceScope( me );

	for( int i = 1; i < kMaxScanEntities && i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		if( !ent )
			break;
		if( ent == me || ent->index == me->index || !ent->player )
			continue;
		if( ent->curstate.messagenum < me->curstate.messagenum )
			continue;
		if( ent->curstate.modelindex == 0 || ( ent->curstate.effects & EF_NODRAW ) )
			continue;
		if( ent->curstate.spectator || ent->curstate.solid == SOLID_NOT )
			continue;
		if( g_PlayerExtraInfo[ent->index].dead )
			continue;
		const int team = g_PlayerExtraInfo[ent->index].teamnumber;
		if( myTeamKnown && team != TEAM_TERRORIST && team != TEAM_CT )
			continue;
		const bool mate = myTeamKnown && team == myTeam;
		if( mate && !showTeam )
			continue;

		float zMin = ent->curstate.mins[2], zMax = ent->curstate.maxs[2];
		if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
		{
			const bool ducking = ent->curstate.usehull == 1;
			zMin = ducking ? kDuckMinZ : kStandMinZ;
			zMax = ducking ? kDuckMaxZ : kStandMaxZ;
		}
		float top[3] = { ent->origin[0], ent->origin[1], ent->origin[2] + zMax };
		float bot[3] = { ent->origin[0], ent->origin[1], ent->origin[2] + zMin };
		if( !AimMath::IsFinite3( top ) )
			continue;

		const float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1], dz = ent->origin[2] - eye[2];
		const float dist = std::sqrt( dx * dx + dy * dy + dz * dz );
		if( range > 0.0f && dist > range )
			continue;

		float st[3], sb[3];
		if( gEngfuncs.pTriAPI->WorldToScreen( top, st ) || gEngfuncs.pTriAPI->WorldToScreen( bot, sb ) )
			continue; // behind the camera
		const float ty = YPROJECT( st[1] ), by = YPROJECT( sb[1] );
		const float cx = XPROJECT( ( st[0] + sb[0] ) * 0.5f );
		const float h = by - ty;
		if( !std::isfinite( h ) || h < 2.0f || h > ScreenHeight * 4.0f )
			continue;
		const float w = h * 0.45f;
		const int x0 = (int)( cx - w * 0.5f ), y0 = (int)ty, bw = (int)w, bh = (int)h;
		if( x0 > ScreenWidth || x0 + bw < 0 || y0 > ScreenHeight || y0 + bh < 0 )
			continue;

		// teammate blue, visible enemy yellow, enemy behind something red
		int r = 255, g = 40, b = 40;
		if( mate )
		{
			r = 60; g = 140; b = 255;
		}
		else
		{
			float mid[3] = { ent->origin[0], ent->origin[1], ent->origin[2] + ( zMin + zMax ) * 0.5f };
			if( IsVisible( eye, mid, ent->index ) )
			{
				r = 255; g = 220; b = 40;
			}
		}

		FillRGBA( x0, y0, bw, thick, r, g, b, 255 );
		FillRGBA( x0, y0 + bh - thick, bw, thick, r, g, b, 255 );
		FillRGBA( x0, y0, thick, bh, r, g, b, 255 );
		FillRGBA( x0 + bw - thick, y0, thick, bh, r, g, b, 255 );

		if( showName || showDist )
		{
			char text[96];
			const char *name = g_PlayerInfoList[ent->index].name;
			if( !name )
				name = "";
			if( showName && showDist )
				snprintf( text, sizeof( text ), "%s  %d", name, (int)dist );
			else if( showName )
				snprintf( text, sizeof( text ), "%s", name );
			else
				snprintf( text, sizeof( text ), "%d", (int)dist );
			gEngfuncs.pfnDrawSetTextColor( r / 255.0f, g / 255.0f, b / 255.0f );
			gEngfuncs.pfnDrawConsoleString( x0, y0 - 14, text );
		}
	}
}
