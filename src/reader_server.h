#ifndef READER_SERVER_H
#define READER_SERVER_H

/* The libsrt side of serve mode: the readers' listener, and the thread that accepts readers,
 * watches them and closes them (readers.h has the rules). It has its own thread so that
 * neither a crowd of readers nor closing one holds up the publishers' accept loop. */

/* Listens on 127.0.0.1:`port` and starts the thread. Returns 0, or -1 after logging why, with
 * nothing left running. Call it after srt_startup() and before a session can start. */
int reader_server_start(int port);

/* Closes the listener and every reader and joins the thread, within about
 * READER_TICK_MS. relay_request_stop() must have been called. */
void reader_server_join(void);

#endif
