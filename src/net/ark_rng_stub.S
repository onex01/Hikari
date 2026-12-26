/* ARK SystemCtrlForUser import adapted from YMPSP (see licenses/YMPSP-MIT.txt). */
	.set noreorder
#include "pspstub.s"

	STUB_START "SystemCtrlForUser", 0x40090000, 0x00010005
	STUB_FUNC  0xB364FBB4, sctrlKernelRand
	STUB_END
