#include "AEConfig.h"
#include "AE_EffectVers.h"

#ifndef AE_OS_WIN
	#include "AE_General.r"
#endif

/* keep in step with NAME / MATCH_NAME / flags / version in LumaFlicker.cpp */
resource 'PiPL' (16000) {
	{
		Kind { AEEffect },
		Name { "Luma Flicker" },
		Category { "Stylize" },
#ifdef AE_OS_WIN
		CodeWin64X86 {"EffectMain"},
#elif defined(AE_OS_MAC)
		CodeMacIntel64 {"EffectMain"},
		CodeMacARM64 {"EffectMain"},
#endif
		AE_PiPL_Version { 2, 0 },
		AE_Effect_Spec_Version { PF_PLUG_IN_VERSION, PF_PLUG_IN_SUBVERS },
		AE_Effect_Version { 32769 /* 0.1 = PF_VERSION(0,1,0,DEVELOP,1), must match the .cpp */ },
		AE_Effect_Info_Flags { 0 },
		AE_Effect_Global_OutFlags { 0x2000004 },
		AE_Effect_Global_OutFlags_2 { 0x8001400 }, /* CPU only */
		AE_Effect_Match_Name { "GV Luma Flicker" },
		AE_Reserved_Info { 8 },
		AE_Effect_Support_URL { "" }
	}
};
