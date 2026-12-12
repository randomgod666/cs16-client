// Aim assist for cs16-client (FWGS/cs16-client, cl_dll).
// Targets are players only: Counter-Strike has no monsters.
#include <cmath>

#include "hud.h"
#include "cl_util.h"
#include "const.h"
#include "cl_entity.h"
#include "entity_state.h"
#include "pmtrace.h"
#include "pm_defs.h"
#include "event_api.h"
#include "usercmd.h"

#include "aim_math.h"
#include "aim_assist.h"

bool CL_IsDead(); // health.cpp

namespace
{
// Upper bound for the entity loop. The engine returns NULL past its own limit.
const int kMaxScanEntities = 1024;

// Hull bounds relative to the origin, used when the entity state carries none.
// Standing hull is 72 units tall, ducking hull is 36. These are the standard
// GoldSrc player hulls, not measured on your build.
const float kStandMinZ = -36.0f, kStandMaxZ = 36.0f;
const float kDuckMinZ = -18.0f, kDuckMaxZ = 18.0f;

// All values are UNCALIBRATED defaults; tune them on the device.
cvar_t *c_mode;        // 0 off, 1 smooth, 2 snap
cvar_t *c_fov;         // aim cone, degrees from the crosshair
cvar_t *c_range;       // max distance in units, 0 = unlimited
cvar_t *c_speed;       // smooth rate, 1/seconds (higher = faster)
cvar_t *c_maxstep;     // smooth cap, degrees per frame, 0 = none
cvar_t *c_height;      // 0 = feet, 1 = top of the hull
cvar_t *c_teamcheck;   // 1 = only enemy team, 0 = anyone alive
cvar_t *c_visible;     // 1 = require line of sight
cvar_t *c_trigger;     // 1 = only assist while the attack button is held
cvar_t *c_silent;      // 1 = change only the usercmd, not the view
cvar_t *c_recoil;      // 0..2, share of the server recoil punch to cancel
cvar_t *c_near_dist;   // units; targets closer than this get the near settings, 0 = off
cvar_t *c_near_height; // aim_height used at close range (upper/middle torso)
cvar_t *c_near_speed;  // 0..1, multiplier on aim_speed at close range
cvar_t *c_friction;    // 1 = touch friction on
cvar_t *c_friction_fov;
cvar_t *c_friction_min;

float g_lookScale = 1.0f;

// Server recoil punch in degrees [pitch, yaw, roll], refreshed every rendered frame.
// Bullets leave along view angles + punch (weapon code: v_angle + punchangle).
float g_punch[3] = { 0.0f, 0.0f, 0.0f };

float Cv( const cvar_t *c, float fallback )
{
	return ( c && std::isfinite( c->value ) ) ? c->value : fallback;
}

struct Candidate
{
	int index;
	float angles[3];
	float distance;  // angular distance from the crosshair, degrees
	float farBlend;  // 0 = close range settings, 1 = normal settings
};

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

// Decides whether ent is a usable target and computes the point to aim at.
bool GetAimPoint( cl_entity_t *me, cl_entity_t *ent, int maxClients, const float eye[3], float farHeight, bool teamCheck, float point[3], float &farBlend )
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
	if( teamCheck )
	{
		const int myTeam = g_PlayerExtraInfo[me->index].teamnumber;
		if( theirTeam != TEAM_TERRORIST && theirTeam != TEAM_CT )
			return false; // unassigned or spectator
		if( myTeam == theirTeam )
			return false;
	}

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

	float zMin = ent->curstate.mins[2];
	float zMax = ent->curstate.maxs[2];
	if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
	{
		const bool ducking = ent->curstate.usehull == 1;
		zMin = ducking ? kDuckMinZ : kStandMinZ;
		zMax = ducking ? kDuckMaxZ : kStandMaxZ;
	}
	point[0] = ent->origin[0];
	point[1] = ent->origin[1];
	point[2] = ent->origin[2] + zMin + ( zMax - zMin ) * aimHeight;
	return AimMath::IsFinite3( point );
}

// Picks the visible target closest to the crosshair within scanFov.
bool FindBestTarget( cl_entity_t *me, const float eye[3], const float viewAngles[3], float scanFov, Candidate &best )
{
	const int maxClients = gEngfuncs.GetMaxClients();
	const float aimHeight = AimMath::Clamp( Cv( c_height, 0.75f ), 0.0f, 1.0f );
	const bool teamCheck = Cv( c_teamcheck, 1.0f ) != 0.0f;
	const bool needVisible = Cv( c_visible, 1.0f ) != 0.0f;
	const float range = Cv( c_range, 0.0f );
	const float rangeSq = range * range;

	bool found = false;
	best.distance = scanFov;
	for( int i = 1; i < kMaxScanEntities && i <= maxClients; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		if( !ent )
			break;

		float point[3];
		float farBlend = 1.0f;
		if( !GetAimPoint( me, ent, maxClients, eye, aimHeight, teamCheck, point, farBlend ) )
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
		if( dist >= best.distance )
			continue;
		if( needVisible && !IsVisible( eye, point, ent->index ) )
			continue;

		best.index = ent->index;
		best.angles[0] = angles[0];
		best.angles[1] = angles[1];
		best.angles[2] = angles[2];
		best.distance = dist;
		best.farBlend = farBlend;
		found = true;
	}
	return found;
}

// Computes the new view angles. Returns true if viewAngles was changed.
bool ComputeAim( float frametime, int buttons, float viewAngles[3] )
{
	g_lookScale = 1.0f;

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
	const float crosshair[3] = { viewAngles[0] + g_punch[0], AimMath::NormalizeAngle( viewAngles[1] + g_punch[1] ), 0.0f };

	Candidate best;
	if( !FindBestTarget( me, eye, crosshair, scanFov, best ) )
		return false;

	if( friction )
		g_lookScale = AimMath::FrictionScale( best.distance, frictionFov, Cv( c_friction_min, 0.35f ) );

	if( mode <= 0 || best.distance > aimFov )
		return false;
	if( Cv( c_trigger, 1.0f ) != 0.0f && !( buttons & IN_ATTACK ) )
		return false;

	// Bullets go along command angles + punch, so aim the command at target - punch.
	const float recoil = AimMath::Clamp( Cv( c_recoil, 1.0f ), 0.0f, 2.0f );
	float want[3] = {
		best.angles[0] - g_punch[0] * recoil,
		AimMath::NormalizeAngle( best.angles[1] - g_punch[1] * recoil ),
		best.angles[2] };

	if( mode == 2 )
	{
		viewAngles[0] = AimMath::Clamp( want[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
		viewAngles[1] = want[1];
		return true;
	}

	// Close range: weaker pull, so the player keeps control of fast fights.
	const float nearSpeed = AimMath::Clamp( Cv( c_near_speed, 0.5f ), 0.0f, 1.0f );
	const float speedMul = nearSpeed + ( 1.0f - nearSpeed ) * best.farBlend;
	const float rate = Cv( c_speed, 12.0f ) * speedMul;
	const float factor = AimMath::SmoothFactor( rate, frametime );
	float out[3];
	AimMath::StepToward( viewAngles, want, factor, Cv( c_maxstep, 0.0f ), out );
	viewAngles[0] = out[0];
	viewAngles[1] = out[1];
	return true;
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
	c_silent = CVAR_CREATE( "aim_silent", "0", FCVAR_ARCHIVE );
	c_recoil = CVAR_CREATE( "aim_recoil", "1", FCVAR_ARCHIVE );
	c_near_dist = CVAR_CREATE( "aim_near_dist", "0", FCVAR_ARCHIVE );
	c_near_height = CVAR_CREATE( "aim_near_height", "0.55", FCVAR_ARCHIVE );
	c_near_speed = CVAR_CREATE( "aim_near_speed", "0.5", FCVAR_ARCHIVE );
	c_friction = CVAR_CREATE( "aim_friction", "0", FCVAR_ARCHIVE );
	c_friction_fov = CVAR_CREATE( "aim_friction_fov", "12", FCVAR_ARCHIVE );
	c_friction_min = CVAR_CREATE( "aim_friction_min", "0.35", FCVAR_ARCHIVE );
}

void AimAssist_PostCreateMove( float frametime, int active, usercmd_s *cmd )
{
	g_lookScale = 1.0f;
	if( !active || !cmd || CL_IsDead() || g_iUser1 )
		return;

	float *cmdAngles = (float *)cmd->viewangles;
	const float original[3] = { cmdAngles[0], cmdAngles[1], cmdAngles[2] };
	float aimed[3] = { original[0], original[1], original[2] };

	if( !ComputeAim( frametime, cmd->buttons, aimed ) )
		return;

	if( Cv( c_silent, 0.0f ) != 0.0f )
	{
		// The player's view stays put, so keep the walking direction the player intended.
		float fwd, side;
		AimMath::RotateMove( cmd->forwardmove, cmd->sidemove, original[1], aimed[1], fwd, side );
		cmd->forwardmove = fwd;
		cmd->sidemove = side;
	}
	else
	{
		gEngfuncs.SetViewAngles( aimed );
	}

	cmdAngles[0] = aimed[0];
	cmdAngles[1] = aimed[1];
	cmdAngles[2] = aimed[2];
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
