	.set noreorder

#include "pspstub.s"

	STUB_START "kdisp",0x40090000,0x00050005
	STUB_FUNC  0xE5334432,kdispSetDisplay
	STUB_FUNC  0xC3CE89E4,kdispHasLcdPower
	STUB_FUNC  0xE4035592,kdispGetBrightness
	STUB_FUNC  0x23AA3178,kdispSetBrightness
	STUB_FUNC  0x65958CBE,kdispRelaunch
	STUB_END
