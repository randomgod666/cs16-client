// Client-side aim assist for cs16-client (cl_dll).
#pragma once

struct usercmd_s;

void AimAssist_Init();
void AimAssist_PostCreateMove( float frametime, int active, struct usercmd_s *cmd );
void AimAssist_SetPunch( const float *punchangle );
float AimAssist_LookScale();
void AimAssist_DrawESP();
void AimAssist_SetWeapon( const char *classname );
void AimAssist_CaptureHitboxes( int entIndex, const void *studioHeader, const float *boneTransform );
