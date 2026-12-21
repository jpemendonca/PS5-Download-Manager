#ifndef WEB_H
#define WEB_H

/* The page and its HTTP API on `port`, served from its own thread. The routes are in docs/SPECS.md,
 * "Contracts". */

/* Starts the server. log_path is the file /api/log reads. Returns 1 on success. */
int web_init(int port, const char *log_path);

/* 1 once the page asked the payload to stop (POST /api/exit). */
int web_exit_requested(void);

/* Stops the server. */
void web_cleanup(void);

#endif /* WEB_H */
