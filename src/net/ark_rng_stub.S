/* ARK SystemCtrlForUser import adapted from YMPSP (see licenses/YMPSP-MIT.txt). */
	.set noreorder
#include "pspstub.s"

	STUB_START "SystemCtrlForUser", 0x40090000, 0x00030005
	STUB_FUNC  0xB364FBB4, sctrlKernelRand
	STUB_FUNC  0xABA7F1B0, sctrlKernelLoadExecVSHMs2
	STUB_FUNC  0xAF22D576, sctrlKernelLoadExecVSHEf2
	STUB_END
