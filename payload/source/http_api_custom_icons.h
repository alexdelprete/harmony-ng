#ifndef HTTP_API_CUSTOM_ICONS_H
#define HTTP_API_CUSTOM_ICONS_H

#ifdef __cplusplus
extern "C" {
#endif

void http_ensure_icons_extracted(void);

/* 1 when /data is on a USB stick (a U-Boot-NG stick system, or the old data-on-stick mode) */
int custom_icons_data_on_usb(void);

int http_api_custom_icons_handle(int client_fd, const char *method, const char *clean_path,
                                 const char *query, const char *body, const char *req);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_API_CUSTOM_ICONS_H */
