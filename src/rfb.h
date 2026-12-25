#ifndef RFB_H
#define RFB_H
#include <signal.h>
/* Serves one viewer over a WebSocket until it goes away or *stop is set.
 * req is its whole (zero ended) HTTP request. */
void rfb_serve(int sock, const char *req, const char *fb_dev, const char *touch_dev, volatile sig_atomic_t *stop);
/* 1 when the request comes from a page of this same server, or from no page. */
int rfb_same_origin(const char *req);
#endif
