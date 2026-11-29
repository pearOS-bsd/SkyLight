/* The menu bar of the window server (sls_menubar.c): what SLSTransactionSetMenuBars (transaction operation 0x60 of SkyLight 26.7.2) gives for one bar. */
#ifndef SLS_MENUBAR_H
#define SLS_MENUBAR_H
#include <stdint.h>

#define MB_MAXBREAK 64
typedef struct {
	uint32_t wid[4];        /* kSLMenuBarImageWindowLight, kSLMenuBarImageWindowDark, kSLMenuBarInactiveImageWindowLight, kSLMenuBarInactiveImageWindowDark */
	uint32_t flags;         /* menuBarFlags (2 for an ordinary application) */
	uint32_t display;       /* menuBarDisplayID */
	uint32_t status_space;  /* menuBarStatusBarAvailableSpace */
	uint32_t first_max_x;   /* kSLMenuBarFirstMenuMaxX: where the Apple menu ends */
	float revealed;         /* kSLMenuBarIsRevealedKey */
	int nbreak;
	int32_t brk[MB_MAXBREAK];   /* menuBarTitleBreakOffsetsArray: the x where each title ends */
} sls_menubar;

void sls_menubar_set(uint32_t owner, const sls_menubar *mb);   /* the bar of a connection */
int sls_menubar_owner_has_bar(uint32_t owner);
void sls_menubar_painted(uint32_t wid);                         /* the content of a client window was painted again (its render window) */
void sls_menubar_refresh(int screen_w, int screen_h);           /* puts the bar of the active application on the screen */
#endif
