#ifndef NGX_AETHER_H
#define NGX_AETHER_H

#include <stddef.h>
#include <stdint.h>
#include <ngx_http_request.h>

#define NGX_OK 0
#define NGX_AGAIN (-2)
#define CR '\r'
#define LF '\n'
#define ngx_hash(key, c) ((key) * 31 + (c))

typedef unsigned char u_char;
typedef intptr_t ngx_int_t;
typedef uintptr_t ngx_uint_t;

typedef struct {
    u_char *pos, *last;
} ngx_buf_t;

typedef struct {
    u_char *uri_start, *uri_end, *uri_ext, *args_start;
    u_char *request_start, *request_end, *method_end;
    u_char *schema_start, *schema_end, *host_start, *host_end;
    u_char *header_name_start, *header_name_end, *header_start, *header_end;
    struct {
        size_t len;
        u_char *data;
    } http_protocol;
    ngx_uint_t method, http_version, state, header_hash, lowcase_index;
    u_char lowcase_header[NGX_HTTP_LC_HEADER_LEN];
    unsigned http_minor : 16;
    unsigned http_major : 16;
    unsigned complex_uri : 1;
    unsigned quoted_uri : 1;
    unsigned plus_in_uri : 1;
    unsigned empty_path_in_uri : 1;
    unsigned invalid_header : 1;
} ngx_http_request_t;

ngx_int_t ngx_http_parse_request_line(ngx_http_request_t *, ngx_buf_t *);
ngx_int_t ngx_http_parse_header_line(ngx_http_request_t *, ngx_buf_t *,
                                     ngx_uint_t allow_underscores);

#endif
