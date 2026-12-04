#ifndef UPDATE_H
#define UPDATE_H

#include "json.h"

#include <stddef.h>

/* Starts the thread that asks GitHub for the project's latest release, now and every few hours. */
void upd_init(void);

/* Stops that thread and waits for it. */
void upd_stop(void);

/* Downloads the latest release's ELF and sends it to the payload loader, which starts it in our
 * place. Returns 0 with err set when there is nothing newer or an update is already on its way. */
int upd_install(char *err, size_t errn);

/* Asks GitHub again now. */
void upd_check(void);

/* "update":{...}, for /api/state. */
void upd_json(jb_t *b);

/* 1 when version a ("v1.2.3" or "1.2.3", a label after it ignored) is newer than b. */
int upd_newer(const char *a, const char *b);

#endif /* UPDATE_H */
