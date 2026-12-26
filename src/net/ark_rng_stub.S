/* ARK SystemCtrlForUser import adapted from YMPSP (see licenses/YMPSP-MIT.txt). */
	.set noreorder
#include "pspimport.s"

	IMPORT_START "SystemCtrlForUser", 0x40090000
	IMPORT_FUNC "SystemCtrlForUser",0xB364FBB4, sctrlKernelRand
	IMPORT_FUNC "SystemCtrlForUser",0x159AF5CC, sctrlHENFindFunction


	IMPORT_START "KUBridge", 0x40090000
	IMPORT_FUNC "KUBridge",0x4C25EA72, kuKernelLoadModule
	IMPORT_FUNC "KUBridge",0x9060F69D, kuKernelCall
