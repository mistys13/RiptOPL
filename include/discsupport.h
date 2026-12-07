#ifndef __DISCSUPPORT_H
#define __DISCSUPPORT_H

int discCheckBusy(void);
int discCheckSupportDeferred(void);
/* Cancel the active physical-disc support check; the worker discards its generation. */
int discCheckCancel(void);
void discLaunch(int (*progress)(void));

#endif
