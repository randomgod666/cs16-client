// Aim assist for cs16-client. Players only. Runs on any server, any mode.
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
#include "net_api.h"
#include "usercmd.h"
#include "triangleapi.h"
#include "studio.h"

#include "aim_math.h"
#include "aim_assist.h"

bool CL_IsDead(); // health.cpp

namespace
{
// Standard GoldSrc hulls, used when the entity state carries none. Not measured.
const float kStandHalf = 36.0f, kDuckHalf = 18.0f;
// Head radius in units, sizes the free zone and effective aim area.
const float kHeadRadius = 9.0f;

const int kMaxPoints = 32;
const int kMaxScanEntities = 1024;
const float kStandMinZ = -kStandHalf, kStandMaxZ = kStandHalf;
const float kDuckMinZ = -kDuckHalf, kDuckMaxZ = kDuckHalf;

// Standard HITGROUP_* numbers (dlls/monsters.h).
const int kUnsetId = -1;
const int kHitGroupHead = 1;
const int kHitGroupChest = 2;
const int kHitGroupStomach = 3;

// Weapon classnames the weapon filter treats as "not a gun".
const char *const kNonGunNames[] = { "weapon_knife", "weapon_c4", "weapon_hegrenade", "weapon_smokegrenade", "weapon_flashbang" };
const int kNonGunCount = (int)( sizeof( kNonGunNames ) / sizeof( kNonGunNames[0] ) );

// UNVERIFIED: the usual CS 1.6 pistol classnames.
const char *const kPistolNames[] = { "weapon_p228", "weapon_glock18", "weapon_usp", "weapon_elite", "weapon_fiveseven", "weapon_deagle" };
const int kPistolCount = (int)( sizeof( kPistolNames ) / sizeof( kPistolNames[0] ) );

// UNVERIFIED: the usual CS 1.6 sniper classnames.
const char *const kSniperNames[] = { "weapon_scout", "weapon_awp", "weapon_sg550", "weapon_g3sg1" };
const int kSniperCount = (int)( sizeof( kSniperNames ) / sizeof( kSniperNames[0] ) );

const float kHitboxMaxAge = 0.15f;  // seconds; older bone data is ignored
const float kTriggerReach = 8192.0f;
const int kMaxHitboxes = 128;

// All defaults are UNCALIBRATED; tune them on the device.
cvar_t *c_mode;        // 0 off, 1 on
cvar_t *c_fov;         // aim cone, degrees, at medium range
cvar_t *c_range;       // max distance in units, 0 = unlimited
cvar_t *c_time;        // smoothing time, seconds (lower = faster)
cvar_t *c_maxspeed;    // turn speed cap, degrees per second
cvar_t *c_height;      // far-aim height: 0 = feet, 1 = top of hull (head/neck)
cvar_t *c_chest;       // close-aim height: chin/chest
cvar_t *c_zone;        // free zone size in head radii, 0 = pull to the centre
cvar_t *c_rcs;         // recoil compensation, 0..1
cvar_t *c_userspeed;   // swipe speed (deg/s) that fully releases the assist
cvar_t *c_near;        // distance where close-aim blend starts
cvar_t *c_far;         // distance where far-aim blend is complete
cvar_t *c_pre;         // 1 = slow pre-aim while not shooting
cvar_t *c_pre_range;   // pre-aim only for targets closer than this, units
cvar_t *c_pre_fov;     // pre-aim cone, degrees
cvar_t *c_pre_time;    // pre-aim smoothing time, seconds
cvar_t *c_pre_speed;   // pre-aim speed cap, degrees per second
cvar_t *c_pre_zone;    // pre-aim free zone, head radii
cvar_t *c_teamcheck;
cvar_t *c_visible;
cvar_t *c_friction;
cvar_t *c_friction_min;
cvar_t *c_usebones;    // 1 = aim at the real head and chest hitboxes
cvar_t *c_multipoint;  // 1 = if the head is hidden, try other visible parts
cvar_t *c_weaponfilter;
cvar_t *c_sniper;      // 1 = full assist with sniper rifles without holding attack
cvar_t *c_lock;
cvar_t *c_lock_margin;
cvar_t *c_triggerbot;
cvar_t *c_esp, *c_esp_name, *c_esp_dist, *c_esp_team, *c_esp_range;
cvar_t *c_debug;
cvar_t *c_react;       // reaction delay before assist engages, seconds
cvar_t *c_jitter;      // visual-only camera wobble, degrees
cvar_t *c_movepen;     // how much movement hurts accuracy, 0..1
cvar_t *c_hesitate;    // random pause before engaging, seconds (max)
cvar_t *c_overshoot;   // tiny overshoot then settle, degrees

// Triggerbot pistol tap: flips every command while the shot is on an enemy.
int g_triggerPhase = 0;
// Held weapon classname as reported by the HUD. Empty = never supplied.
char g_weaponName[48] = "";

struct HitboxSnapshot
{
	float time;
	bool valid[3];
	float pos[3][3];
};
HitboxSnapshot g_hitboxes[MAX_PLAYERS + 1];
bool g_everCaptured = false;
bool g_warnedHitgroup = false;

void WarnOnce( bool &flag, const char *msg )
{
	if( flag )
		return;
	flag = true;
	gEngfuncs.pfnConsolePrint( msg );
}

struct State
{
	float punch[3];        // latest from the refdef
	float applied[2];      // recoil offset currently subtracted from the view
	bool  rcsLatched;      // keep compensating until this spray has settled
	float velocity[2];     // spring state, deg/s
	float lastOut[2];      // view angles left by the previous frame
	bool  haveLast;
	float release;         // 0..1, how much the player has taken over
	int   target;          // entity index of the current target, 0 = none
	float lookScale;
	bool  wasPreAim;
	bool  triggerOn;       // the triggerbot fired on the previous command
	float acquireTime;     // when current target was first seen
	int   lastTargetSeen;  // previous frame's target for delay logic
	float jitterPhase;     // advances over time for visual jitter
	float curvePhase;      // advances per movement for wobble
	float moveAtten;       // 0..1, current movement accuracy multiplier
	float hesitateUntil;   // time before this engagement can start
	float overshootLeft;   // remaining overshoot to apply
	int   overshootAxis;   // 0 pitch, 1 yaw
	float prevOrigin[3];   // last frame local player origin (movement calc)
	bool  haveOrigin;
};
State s = { {0,0,0}, {0,0}, false, {0,0}, {0,0}, false, 0.0f, 0, 1.0f, false, false, 0.0f, 0, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0, {0,0,0}, false };

float Cv( const cvar_t *c, float fallback )
{
	return ( c && std::isfinite( c->value ) ) ? c->value : fallback;
}

// Traces against other players need the same setup the game's own bullet code uses.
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

// True when the server told us which team we are on.
bool MyTeamKnown( const cl_entity_t *me )
{
	const int t = g_PlayerExtraInfo[me->index].teamnumber;
	return t == TEAM_TERRORIST || t == TEAM_CT;
}

bool NameInList( const char *name, const char *const *list, int count )
{
	for( int i = 0; i < count; i++ )
	{
		if( std::strcmp( name, list[i] ) == 0 )
			return true;
	}
	return false;
}

bool WeaponIsPistol()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kPistolNames, kPistolCount );
}

bool WeaponIsSniper()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kSniperNames, kSniperCount );
}

bool WeaponAllowsAssist()
{
	if( Cv( c_weaponfilter, 1.0f ) == 0.0f || g_weaponName[0] == '\0' )
		return true;
	return !NameInList( g_weaponName, kNonGunNames, kNonGunCount );
}

bool HitGroupsConfigured()
{
	return kHitGroupHead != kUnsetId && kHitGroupChest != kUnsetId && kHitGroupStomach != kUnsetId;
}

// Bone-derived aim point for one player. slot: 0 head, 1 chest, 2 stomach.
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

// Fills pts with the points to try on one player, best first.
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
			if( bestD >= 0.04f )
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
		float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1];
		const float len = std::sqrt( dx * dx + dy * dy );
		if( len > 1.0f )
		{
			const float sx = dy / len * 14.0f, sy = -dx / len * 14.0f;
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

void Reset()
{
	s.triggerOn = false;
	g_triggerPhase = 0;
	s.applied[0] = s.applied[1] = 0.0f;
	s.velocity[0] = s.velocity[1] = 0.0f;
	s.rcsLatched = false;
	s.haveLast = false;
	s.release = 0.0f;
	s.target = 0;
	s.lookScale = 1.0f;
	s.acquireTime = 0.0f;
	s.lastTargetSeen = 0;
	s.jitterPhase = 0.0f;
	s.curvePhase = 0.0f;
	s.moveAtten = 1.0f;
	s.hesitateUntil = 0.0f;
	s.overshootLeft = 0.0f;
	s.overshootAxis = 0;
	s.prevOrigin[0] = s.prevOrigin[1] = s.prevOrigin[2] = 0.0f;
	s.haveOrigin = false;
}

struct Target
{
	int   index;
	float error[2];   // target minus where the gun points now, degrees
	float errorDeg;
	float distance;   // world units
};

bool GetEyePosition( cl_entity_t *me, float out[3] )
{
	float viewOfs[3] = { 0.0f, 0.0f, 0.0f };
	gEngfuncs.pEventAPI->EV_LocalPlayerViewheight( viewOfs );
	for( int i = 0; i < 3; i++ )
		out[i] = me->origin[i] + viewOfs[i];
	return AimMath::IsFinite3( out );
}

// A live player the assist may act on.
bool IsValidTarget( cl_entity_t *me, cl_entity_t *ent, int maxClients, bool teamCheck )
{
	if( !ent || ent == me || ent->index == me->index || !ent->player )
		return false;
	if( ent->index < 1 || ent->index > maxClients || ent->index > MAX_PLAYERS )
		return false;
	if( ent->curstate.messagenum < me->curstate.messagenum ) // stale
		return false;
	if( ent->curstate.modelindex == 0 || ( ent->curstate.effects & EF_NODRAW ) )
		return false;
	if( ent->curstate.spectator || ent->curstate.solid == SOLID_NOT )
		return false;
	const extra_player_info_t &info = g_PlayerExtraInfo[ent->index];
	if( info.dead )
		return false;
	if( teamCheck && MyTeamKnown( me ) )
	{
		if( info.teamnumber != TEAM_TERRORIST && info.teamnumber != TEAM_CT )
			return false;
		if( info.teamnumber == g_PlayerExtraInfo[me->index].teamnumber )
			return false;
	}
	return true;
}

bool IsVisible( const float eye[3], const float point[3], int targetIndex )
{
	pmtrace_t tr;
	float start[3] = { eye[0], eye[1], eye[2] };
	float end[3] = { point[0], point[1], point[2] };
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( start, end, PM_STUDIO_BOX, -1, &tr );
	return tr.fraction >= 1.0f || gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr ) == targetIndex;
}

bool EvaluateEntity( cl_entity_t *me, cl_entity_t *ent, const float eye[3], const float gunAngles[3],
	float punchDeg, bool preAim, Target &out )
{
	if( !IsValidTarget( me, ent, gEngfuncs.GetMaxClients(), Cv( c_teamcheck, 1.0f ) != 0.0f ) )
		return false;

	float zMin = ent->curstate.mins[2], zMax = ent->curstate.maxs[2];
	if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
	{
		zMax = ent->curstate.usehull == 1 ? kDuckHalf : kStandHalf;
		zMin = -zMax;
	}

	float point[3] = { ent->origin[0], ent->origin[1], ent->origin[2] };
	if( !AimMath::IsFinite3( point ) )
		return false;
	const float dx = point[0] - eye[0], dy = point[1] - eye[1], dz = point[2] - eye[2];
	out.distance = std::sqrt( dx * dx + dy * dy + dz * dz );
	const float range = preAim ? Cv( c_pre_range, 800.0f ) : Cv( c_range, 0.0f );
	if( range > 0.0f && out.distance > range )
		return false;

	// Adaptive height: far = head/high-neck, close = chin/chest. Strong at range.
	const float nearDist = Cv( c_near, 350.0f );
	const float farDist = Cv( c_far, 1100.0f );
	float nearness = 1.0f - AimMath::Clamp( ( out.distance - nearDist ) /
		( farDist > nearDist + 1.0f ? farDist - nearDist : 1.0f ), 0.0f, 1.0f );
	const float spray = AimMath::Clamp( ( punchDeg - 1.5f ) / 4.0f, 0.0f, 1.0f );
	const float farHeight = AimMath::Clamp( Cv( c_height, 0.92f ), 0.0f, 1.0f ); // head/high-neck
	const float closeHeight = AimMath::Clamp( Cv( c_chest, 0.68f ), 0.0f, 1.0f ); // chin/chest
	// Far targets resist the spray drop (headshot dominant). Close targets drop fully.
	float sprayDrop = spray * 0.05f * nearness;
	float height = farHeight + ( closeHeight - farHeight ) * nearness - sprayDrop;
	height = AimMath::Clamp( height, 0.0f, 1.0f );

	// Real hitboxes when the renderer has drawn this player recently.
	float bone[3], chestBone[3];
	const float now = gEngfuncs.GetClientTime();
	const bool haveBone = Cv( c_usebones, 1.0f ) != 0.0f && GetHitboxPoint( ent->index, 0, now, bone );
	if( haveBone && GetHitboxPoint( ent->index, 1, now, chestBone ) )
	{
		for( int i = 0; i < 3; i++ )
			bone[i] += ( chestBone[i] - bone[i] ) * nearness;
	}

	float pts[kMaxPoints][3];
	const bool needVisible = Cv( c_visible, 1.0f ) != 0.0f;
	const int count = BuildAimPoints( ent, eye, height, zMin, zMax,
		needVisible && Cv( c_multipoint, 1.0f ) != 0.0f, haveBone ? bone : nullptr, pts, kMaxPoints );

	bool chosen = false;
	for( int k = 0; k < count && !chosen; k++ )
	{
		if( !AimMath::IsFinite3( pts[k] ) )
			continue;
		if( needVisible && !IsVisible( eye, pts[k], ent->index ) )
			continue;
		point[0] = pts[k][0];
		point[1] = pts[k][1];
		point[2] = pts[k][2];
		chosen = true;
	}
	if( !chosen )
		return false;

	float angles[3];
	if( !AimMath::DirectionToAngles( eye, point, angles ) )
		return false;
	out.index = ent->index;
	out.error[0] = AimMath::NormalizeAngle( angles[0] - gunAngles[0] );
	out.error[1] = AimMath::NormalizeAngle( angles[1] - gunAngles[1] );
	const float yawScaled = out.error[1] * std::cos( gunAngles[0] / AimMath::kRadToDeg );
	out.errorDeg = std::sqrt( out.error[0] * out.error[0] + yawScaled * yawScaled );

	// Adaptive cone: wide up close, tight at range so far shots stay head-only.
	const float baseFov = preAim ? Cv( c_pre_fov, 13.0f ) : Cv( c_fov, 12.0f );
	float distScale = 600.0f / ( out.distance + 1.0f );
	distScale = AimMath::Clamp( distScale, 0.35f, 2.2f );
	// Far: slight tighten (headshot discipline). Close: full.
	const float adaptive = ( out.distance > 900.0f ) ? 0.85f : 1.0f;
	const float cone = baseFov * distScale * adaptive;
	if( out.errorDeg > cone )
		return false;

	return true;
}

// Closest to the crosshair, but stays on the current target unless another is
// clearly closer, so it does not flip between two targets mid-spray.
bool FindTarget( cl_entity_t *me, const float eye[3], const float gunAngles[3], float punchDeg, bool preAim, Target &best )
{
	PlayerTraceScope traceScope( me ); // one trace setup for the whole scan

	const bool lockOn = Cv( c_lock, 1.0f ) != 0.0f;
	const float margin = AimMath::Clamp( Cv( c_lock_margin, 3.0f ), 0.0f, 45.0f );
	bool found = false, lockedFound = false;
	Target locked;
	const int maxClients = gEngfuncs.GetMaxClients();
	for( int i = 1; i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		Target t;
		if( !ent || !EvaluateEntity( me, ent, eye, gunAngles, punchDeg, preAim, t ) )
			continue;
		if( lockOn && t.index == s.target )
		{
			locked = t;
			lockedFound = true;
		}
		if( !found || t.errorDeg < best.errorDeg )
		{
			best = t;
			found = true;
		}
	}
	if( lockedFound && best.errorDeg >= locked.errorDeg - margin )
		best = locked;
	return found;
}

// True if a shot from the eye along shotAngles hits a valid enemy player.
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
	const float shot[3] = { cmdAngles[0] + s.punch[0], AimMath::NormalizeAngle( cmdAngles[1] + s.punch[1] ), 0.0f };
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
	c_fov = CVAR_CREATE( "aim_fov", "12", FCVAR_ARCHIVE );
	c_range = CVAR_CREATE( "aim_range", "0", FCVAR_ARCHIVE );
	c_time = CVAR_CREATE( "aim_time", "0.07", FCVAR_ARCHIVE );
	c_maxspeed = CVAR_CREATE( "aim_maxspeed", "200", FCVAR_ARCHIVE );
	c_height = CVAR_CREATE( "aim_height", "0.92", FCVAR_ARCHIVE );
	c_chest = CVAR_CREATE( "aim_chest", "0.68", FCVAR_ARCHIVE );
	c_zone = CVAR_CREATE( "aim_zone", "0.45", FCVAR_ARCHIVE );
	c_rcs = CVAR_CREATE( "aim_recoil", "1.0", FCVAR_ARCHIVE );
	c_userspeed = CVAR_CREATE( "aim_user_speed", "90", FCVAR_ARCHIVE );
	c_near = CVAR_CREATE( "aim_dist_near", "350", FCVAR_ARCHIVE );
	c_far = CVAR_CREATE( "aim_dist_far", "1100", FCVAR_ARCHIVE );
	c_pre = CVAR_CREATE( "aim_preaim", "1", FCVAR_ARCHIVE );
	c_pre_range = CVAR_CREATE( "aim_preaim_range", "950", FCVAR_ARCHIVE );
	c_pre_fov = CVAR_CREATE( "aim_preaim_fov", "13", FCVAR_ARCHIVE );
	c_pre_time = CVAR_CREATE( "aim_preaim_time", "0.20", FCVAR_ARCHIVE );
	c_pre_speed = CVAR_CREATE( "aim_preaim_speed", "26", FCVAR_ARCHIVE );
	c_pre_zone = CVAR_CREATE( "aim_preaim_zone", "0.55", FCVAR_ARCHIVE );
	c_teamcheck = CVAR_CREATE( "aim_teamcheck", "1", FCVAR_ARCHIVE );
	c_visible = CVAR_CREATE( "aim_visible", "1", FCVAR_ARCHIVE );
	c_friction = CVAR_CREATE( "aim_friction", "0", FCVAR_ARCHIVE );
	c_friction_min = CVAR_CREATE( "aim_friction_min", "0.6", FCVAR_ARCHIVE );
	c_usebones = CVAR_CREATE( "aim_usebones", "1", FCVAR_ARCHIVE );
	c_multipoint = CVAR_CREATE( "aim_multipoint", "1", FCVAR_ARCHIVE );
	c_weaponfilter = CVAR_CREATE( "aim_weaponfilter", "1", FCVAR_ARCHIVE );
	c_sniper = CVAR_CREATE( "aim_sniper", "1", FCVAR_ARCHIVE );
	c_lock = CVAR_CREATE( "aim_lock", "1", FCVAR_ARCHIVE );
	c_lock_margin = CVAR_CREATE( "aim_lock_margin", "3", FCVAR_ARCHIVE );
	c_triggerbot = CVAR_CREATE( "aim_triggerbot", "0", FCVAR_ARCHIVE );
	c_esp = CVAR_CREATE( "esp", "0", FCVAR_ARCHIVE );
	c_esp_name = CVAR_CREATE( "esp_name", "1", FCVAR_ARCHIVE );
	c_esp_dist = CVAR_CREATE( "esp_dist", "1", FCVAR_ARCHIVE );
	c_esp_team = CVAR_CREATE( "esp_team", "0", FCVAR_ARCHIVE );
	c_esp_range = CVAR_CREATE( "esp_range", "0", FCVAR_ARCHIVE );
	c_debug = CVAR_CREATE( "aim_debug", "0", FCVAR_ARCHIVE );
	c_react = CVAR_CREATE( "aim_react", "0.075", FCVAR_ARCHIVE );
	c_jitter = CVAR_CREATE( "aim_jitter", "0.10", FCVAR_ARCHIVE );
	c_movepen = CVAR_CREATE( "aim_movepen", "0.15", FCVAR_ARCHIVE );
	c_hesitate = CVAR_CREATE( "aim_hesitate", "0.06", FCVAR_ARCHIVE );
	c_overshoot = CVAR_CREATE( "aim_overshoot", "0.8", FCVAR_ARCHIVE );
}

void AimAssist_SetPunch( const float *punchangle )
{
	for( int i = 0; i < 3; i++ )
	{
		const float v = punchangle ? punchangle[i] : 0.0f;
		s.punch[i] = std::isfinite( v ) ? AimMath::Clamp( v, -45.0f, 45.0f ) : 0.0f;
	}
}

namespace
{
void ApplyAim( float frametime, int active, usercmd_s *cmd )
{
	s.lookScale = 1.0f;
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || Cv( c_mode, 0.0f ) == 0.0f || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS || !( frametime > 0.0f ) )
	{
		Reset();
		return;
	}

	float view[3] = { cmd->viewangles[0], cmd->viewangles[1], cmd->viewangles[2] };
	if( !AimMath::IsFinite3( view ) )
	{
		Reset();
		return;
	}

	// Whatever moved the view since last frame is the player.
	float userPitch = 0.0f, userYaw = 0.0f;
	if( s.haveLast )
	{
		userPitch = AimMath::NormalizeAngle( view[0] - s.lastOut[0] );
		userYaw = AimMath::NormalizeAngle( view[1] - s.lastOut[1] );
	}

	const bool ducked = ( me->curstate.usehull == 1 );
	const bool shooting = ( cmd->buttons & IN_ATTACK ) != 0 || s.triggerOn
		|| ( Cv( c_sniper, 1.0f ) != 0.0f && WeaponIsSniper() );
	const float punchDeg = std::sqrt( s.punch[0] * s.punch[0] + s.punch[1] * s.punch[1] );

	float eye[3];
	const bool haveEye = GetEyePosition( me, eye );

	// Recoil: cancel the change in kick directly, with no smoothing.
	if( shooting && s.target )
		s.rcsLatched = true;
	else if( !shooting && punchDeg < 0.05f )
		s.rcsLatched = false;
	float rcs = s.rcsLatched ? AimMath::Clamp( Cv( c_rcs, 1.0f ), 0.0f, 1.0f ) : 0.0f;
	if( ducked )
		rcs = AimMath::Clamp( rcs * 1.3f, 0.0f, 1.0f ); // crouch: steadier spray
	for( int i = 0; i < 2; i++ )
	{
		const float want = s.punch[i] * rcs;
		view[i] -= want - s.applied[i];
		s.applied[i] = want;
	}

	// Bullets and the rendered view both follow view + punch.
	const float gun[3] = { view[0] + s.punch[0], view[1] + s.punch[1], 0.0f };

	// Two separate behaviours: the assist while shooting, and a slow pre-aim before.
	const bool preAim = !shooting;
	const bool wanted = WeaponAllowsAssist() && ( shooting || Cv( c_pre, 1.0f ) != 0.0f );

	Target target;
	const bool found = wanted && haveEye && FindTarget( me, eye, gun, punchDeg, preAim, target );
	if( !found || target.index != s.target || preAim != s.wasPreAim )
		s.velocity[0] = s.velocity[1] = 0.0f;
	s.target = found ? target.index : 0;
	s.wasPreAim = preAim;

	// Reaction delay + random hesitate so timing is never identical.
	const float nowT = gEngfuncs.GetClientTime();
	if( found && target.index != s.lastTargetSeen )
	{
		s.acquireTime = nowT;
		s.lastTargetSeen = target.index;
		// random extra 0..aim_hesitate seconds
		const float hmax = AimMath::Clamp( Cv( c_hesitate, 0.06f ), 0.0f, 0.5f );
		const float r = std::fmod( (std::fabs)( std::sin( nowT * 127.31f + target.index * 3.7f ) ) * 91.7f, 1.0f );
		s.hesitateUntil = nowT + hmax * r;
		// schedule a small overshoot on a random axis
		const float ov = AimMath::Clamp( Cv( c_overshoot, 0.8f ), 0.0f, 3.0f );
		s.overshootLeft = ov;
		s.overshootAxis = ( ( (int)( nowT * 100.0f ) ^ target.index ) & 1 );
	}
	else if( !found )
	{
		s.lastTargetSeen = 0;
		s.hesitateUntil = 0.0f;
	}
	bool reactReady = true;
	if( found )
	{
		if( Cv( c_react, 0.0f ) > 0.0f )
			reactReady = ( nowT - s.acquireTime ) >= Cv( c_react, 0.0f );
		if( reactReady && nowT < s.hesitateUntil )
			reactReady = false;
	}

	// Swiping away from the target releases the assist; it eases back after.
	const float userSpeed = std::sqrt( userPitch * userPitch + userYaw * userYaw ) / frametime;
	float taken = AimMath::Clamp( userSpeed / AimMath::Clamp( Cv( c_userspeed, 90.0f ), 1.0f, 2000.0f ), 0.0f, 1.0f );
	if( found && userPitch * target.error[0] + userYaw * target.error[1] > 0.0f )
		taken *= 0.3f; // moving toward the target: keep helping
	s.release = taken > s.release ? taken : AimMath::Clamp( s.release - frametime * 4.0f, taken, 1.0f );

	if( found && reactReady )
	{
		const float zoneSize = preAim ? Cv( c_pre_zone, 0.55f ) : Cv( c_zone, 0.45f );
		const float zone = AimMath::AngularRadius( kHeadRadius, target.distance ) * AimMath::Clamp( zoneSize, 0.0f, 5.0f );
		const float smoothTime = preAim ? Cv( c_pre_time, 0.20f ) : Cv( c_time, 0.07f );
		const float speedCap = preAim ? Cv( c_pre_speed, 26.0f ) : Cv( c_maxspeed, 200.0f );
		const float weight = AimMath::ZoneWeight( target.errorDeg, zone ) * ( 1.0f - s.release );
		const float maxStep = AimMath::Clamp( speedCap, 1.0f, 2000.0f ) * frametime;

		// Movement penalty: crouching steadies you, walking/running hurts.
		float moveSpeed = 0.0f;
		if( s.haveOrigin && frametime > 0.0f )
		{
			const float ddx = me->origin[0] - s.prevOrigin[0];
			const float ddy = me->origin[1] - s.prevOrigin[1];
			moveSpeed = std::sqrt( ddx * ddx + ddy * ddy ) / frametime;
		}
		float moveNorm = AimMath::Clamp( moveSpeed / 250.0f, 0.0f, 1.0f );
		if( ducked )
			moveNorm *= 0.2f; // crouched stance: near-zero penalty
		const float pen = AimMath::Clamp( Cv( c_movepen, 0.15f ), 0.0f, 1.0f );
		s.moveAtten = 1.0f - moveNorm * pen;
		// Inaccuracy from movement: blur the aim point slightly
		if( moveNorm > 0.05f )
		{
			s.curvePhase += frametime * 9.0f;
			const float blurPitch = std::sin( s.curvePhase * 2.1f ) * moveNorm * pen * 1.1f;
			const float blurYaw   = std::sin( s.curvePhase * 1.7f + 0.8f ) * moveNorm * pen * 1.1f;
			view[0] += blurPitch * 0.15f;
			view[1] += blurYaw * 0.15f;
		}

		// Overshoot: tiny kick past the target on first frames, then settle.
		if( s.overshootLeft > 0.001f )
		{
			const float ovStep = AimMath::Clamp( s.overshootLeft * frametime * 14.0f, 0.0f, s.overshootLeft );
			s.overshootLeft -= ovStep;
			const float sign = std::sin( nowT * 53.13f + target.index * 1.9f ) >= 0.0f ? 1.0f : -1.0f;
			if( s.overshootAxis == 0 )
				view[0] += ovStep * sign;
			else
				view[1] += ovStep * sign;
		}

		for( int i = 0; i < 2; i++ )
		{
			s.velocity[i] *= 1.0f - s.release; // no coasting against a swipe
			float err = target.error[i] * weight * s.moveAtten;
			float step = AimMath::SpringStep( err, s.velocity[i], smoothTime, frametime );
			view[i] += AimMath::Clamp( step, -maxStep, maxStep );
		}

		if( Cv( c_friction, 0.0f ) != 0.0f && target.errorDeg < zone * 3.0f )
			s.lookScale = AimMath::Clamp( Cv( c_friction_min, 0.6f ), 0.1f, 1.0f );
	}

	view[0] = AimMath::Clamp( view[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
	view[1] = AimMath::NormalizeAngle( view[1] );
	s.lastOut[0] = view[0];
	s.lastOut[1] = view[1];
	s.haveLast = true;

	cmd->viewangles[0] = view[0];
	cmd->viewangles[1] = view[1];

	// Visual-only jitter: camera wobble, does not affect actual aim (cmd->viewangles).
	float visView[3] = { view[0], view[1], view[2] };
	const float jit = AimMath::Clamp( Cv( c_jitter, 0.0f ), 0.0f, 2.0f );
	if( jit > 0.0f )
	{
		s.jitterPhase += frametime * 7.3f;
		visView[0] += std::sin( s.jitterPhase * 1.7f ) * jit;
		visView[1] += std::sin( s.jitterPhase * 2.3f + 1.1f ) * jit;
		visView[0] = AimMath::Clamp( visView[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
		visView[1] = AimMath::NormalizeAngle( visView[1] );
	}

	// Track origin for next frame's movement speed.
	s.prevOrigin[0] = me->origin[0];
	s.prevOrigin[1] = me->origin[1];
	s.prevOrigin[2] = me->origin[2];
	s.haveOrigin = true;

	gEngfuncs.SetViewAngles( visView );
}

} // namespace

void AimAssist_PostCreateMove( float frametime, int active, usercmd_s *cmd )
{
	ApplyAim( frametime, active, cmd );

	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS )
	{
		s.triggerOn = false;
		g_triggerPhase = 0;
		return;
	}
	const bool held = ( cmd->buttons & IN_ATTACK ) != 0;
	ApplyTriggerbot( cmd );
	s.triggerOn = !held && ( ( cmd->buttons & IN_ATTACK ) != 0 || g_triggerPhase != 0 );
}

float AimAssist_LookScale()
{
	return s.lookScale;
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

// Stores the head, chest and stomach hitbox centres of one player in world space.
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
