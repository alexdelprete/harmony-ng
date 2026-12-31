#ifndef HTTP_API_PLUGINS_H
#define HTTP_API_PLUGINS_H

#ifdef __cplusplus
extern "C" {
#endif

int http_api_plugins_handle(int client_fd, const char *method, const char *path,
                            const char *query, const char *body, const char *req);

/* 1 when this is a GET of a plugin's setup page with a ticket from POST /api/plugins/:id/setup-page
 * that still holds: the request is let in without a sign-in. The ticket is used up. */
int http_api_plugins_take_page_ticket(const char *method, const char *path, const char *query);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_API_PLUGINS_H */
