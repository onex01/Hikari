#include "http_response.h"

#include <stdint.h>
#include <string.h>
#include <strings.h>

enum { LINE_CAPACITY = 1024, HEADER_LIMIT = 8192 };

typedef struct {
    HttpRead read;
    HttpSink sink;
    void *sink_context;
    void *context;
    int error;
    size_t pos, end;
    unsigned char buffer[1024];
} Reader;

static int fill(Reader *reader)
{
    if (reader->pos < reader->end)
        return 1;
    int count = reader->read(reader->context, reader->buffer, sizeof(reader->buffer));
    if (count <= 0) {
        reader->error = count;
        return 0;
    }
    reader->pos = 0;
    reader->end = (size_t)count;
    return 1;
}

static int read_line(Reader *reader, char line[LINE_CAPACITY])
{
    size_t length = 0;
    while (length < LINE_CAPACITY - 1 && fill(reader)) {
        unsigned char byte = reader->buffer[reader->pos++];
        if (byte == '\r') {
            if (!fill(reader) || reader->buffer[reader->pos++] != '\n')
                return -1;
            line[length] = '\0';
            return (int)length;
        }
        if ((byte < ' ' && byte != '\t') || byte == 127)
            return -1;
        line[length++] = (char)byte;
    }
    return -1;
}

static size_t read_body(Reader *reader, char *body, size_t remaining)
{
    size_t copied = 0;
    while (remaining > 0 && fill(reader)) {
        size_t available = reader->end - reader->pos;
        size_t count = available < remaining ? available : remaining;
        if (reader->sink) {
            if (reader->sink(reader->sink_context, reader->buffer + reader->pos, count)) {
                reader->error = -1;
                break;
            }
        } else memcpy(body + copied, reader->buffer + reader->pos, count);
        reader->pos += count;
        copied += count;
        remaining -= count;
    }
    return copied;
}

static int read_number(const char *text, unsigned int base, uint64_t *number)
{
    const char *start = text;
    uint64_t result = 0;
    for (; *text; ++text) {
        unsigned int digit;
        if (*text >= '0' && *text <= '9')
            digit = (unsigned int)(*text - '0');
        else if (base == 16 && (*text | 32) >= 'a' && (*text | 32) <= 'f')
            digit = (unsigned int)((*text | 32) - 'a' + 10);
        else
            break;
        if (result > (UINT64_MAX - digit) / base)
            return 0;
        result = result * base + digit;
    }
    if (text == start || (*text && !(base == 16 && *text == ';')))
        return 0;
    *number = result;
    return 1;
}

static int read_range(char *value, HttpResponse *response)
{
    if (response->total || strncmp(value, "bytes ", 6)) return -1;
    char *start = value + 6;
    char *end = strchr(start, '-');
    char *total = end ? strchr(end + 1, '/') : NULL;
    if (!total) return -1;
    *end++ = 0;
    *total++ = 0;
    uint64_t first, last, length;
    if (!read_number(start, 10, &first) || !read_number(end, 10, &last) ||
        !read_number(total, 10, &length) || first > last || last >= length) return -1;
    response->range_start = first;
    response->range_end = last;
    response->total = length;
    return 0;
}

static int connection_closes(const char *value)
{
    while (*value) {
        value += strspn(value, " ,\t");
        size_t length = strcspn(value, ",");
        size_t token_length = length;
        while (token_length && (value[token_length - 1] == ' ' || value[token_length - 1] == '\t'))
            --token_length;
        if (token_length == 5 && !strncasecmp(value, "close", 5)) return 1;
        value += length;
    }
    return 0;
}

static const char *read_response(Reader *reader, HttpResponse *response, char *body, size_t capacity,
                                 const HttpRange *range)
{
    char line[LINE_CAPACITY];
    int length = read_line(reader, line);
    if (length < 12 || (strncmp(line, "HTTP/1.1 ", 9) && strncmp(line, "HTTP/1.0 ", 9)) ||
        (line[12] != '\0' && line[12] != ' ') || line[9] < '1' || line[9] > '5' ||
        line[10] < '0' || line[10] > '9' || line[11] < '0' || line[11] > '9')
        return "Invalid HTTP status line";
    response->status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + line[11] - '0';

    response->reusable = line[7] == '1';
    size_t total_headers = (size_t)length + 2;
    int chunked = 0, has_length = 0;
    uint64_t content_length = 0;
    for (;;) {
        length = read_line(reader, line);
        if (length < 0)
            return "Incomplete or oversized HTTP header";
        total_headers += (size_t)length + 2;
        if (total_headers > HEADER_LIMIT)
            return "HTTP header limit exceeded";
        if (length == 0)
            break;

        char *value = strchr(line, ':');
        if (value == NULL || value == line)
            return "Invalid HTTP header";
        *value++ = '\0';
        value += strspn(value, " \t");
        char *end = value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';

        if (reader->sink && !strcasecmp(line, "Content-Range") && read_range(value, response))
            return "Invalid Content-Range";
        if (!strcasecmp(line, "Connection") && connection_closes(value)) response->reusable = 0;
        if (!strcasecmp(line, "Location") && strlen(value) < sizeof(response->location))
            strcpy(response->location, value);
        if (strcasecmp(line, "Transfer-Encoding") == 0) {
            if (chunked || strcasecmp(value, "chunked") != 0)
                return "Unsupported HTTP transfer encoding";
            chunked = 1;
        } else if (strcasecmp(line, "Content-Length") == 0) {
            uint64_t count;
            if (!read_number(value, 10, &count) || (has_length && count != content_length))
                return "Invalid Content-Length";
            has_length = 1;
            content_length = count;
        } else if (strcasecmp(line, "Content-Encoding") == 0) {
            if (strcasecmp(value, "identity") != 0)
                return "Unsupported HTTP content encoding";
        } else if (strcasecmp(line, "Content-Type") == 0) {
            const char *separator = value + strcspn(value, "; \t");
            size_t type_length = (size_t)(separator - value);
            response->is_json = type_length == sizeof("application/json") - 1 &&
                                strncasecmp(value, "application/json", type_length) == 0;
        }
    }

    if (response->status < 200 || response->status == 204 || response->status == 304) {
        if (response->status < 200 || (response->status == 204 && (chunked || content_length)))
            response->reusable = 0;
        return NULL;
    }
    if (reader->sink && response->status != (range ? 206 : 200)) {
        response->reusable = 0;
        return NULL;
    }
    if (range) {
        if (!response->total || response->range_start != range->start) return "Invalid media range";
        uint64_t last = range->end < response->total ? range->end : response->total - 1;
        uint64_t length = last - range->start + 1;
        if (response->range_end != last || length > capacity ||
            (has_length && length != content_length)) return "Invalid media range length";
        capacity = length;
        if (!chunked) {
            has_length = 1;
            content_length = length;
        }
    }
    if (!chunked) {
        if (!has_length) response->reusable = 0;
        if (has_length && content_length > capacity)
            return "HTTP body exceeds size limit";
        size_t limit = has_length ? (size_t)content_length : capacity;
        response->length = read_body(reader, body, limit);
        if (!has_length && response->length == limit && fill(reader))
            return "HTTP body exceeds size limit";
        if ((has_length && response->length != limit) || reader->error != 0)
            return "Incomplete HTTP body";
        return NULL;
    }

    if (has_length)
        return "Conflicting HTTP body framing";
    for (;;) {
        uint64_t chunk_size;
        if (read_line(reader, line) < 0 || !read_number(line, 16, &chunk_size))
            return "Invalid or incomplete HTTP chunk size";
        if (chunk_size == 0) {
            size_t trailers = 0;
            do {
                length = read_line(reader, line);
                if (length < 0)
                    return "Incomplete HTTP trailers";
                trailers += (size_t)length + 2;
                if (trailers > HEADER_LIMIT)
                    return "HTTP trailer limit exceeded";
            } while (length > 0);
            return range && response->length != capacity ? "Incomplete HTTP range" : NULL;
        }

        if (chunk_size > capacity - response->length)
            return "HTTP body exceeds size limit";
        size_t copied = read_body(reader, body ? body + response->length : NULL, (size_t)chunk_size);
        response->length += copied;
        if (copied != chunk_size)
            return "Incomplete HTTP chunk body";
        if (read_line(reader, line) != 0)
            return "Missing HTTP chunk delimiter";
    }
}

const char *http_read_response(HttpRead read, void *context, HttpResponse *response,
                               char *body, size_t capacity, int *io_error)
{
    Reader reader = { .read = read, .context = context };
    *response = (HttpResponse){0};
    const char *message = read_response(&reader, response, body, capacity, NULL);
    *io_error = reader.error;
    if (reader.pos != reader.end || message || reader.error) response->reusable = 0;
    /* This staging buffer can contain authentication response bytes. */
    volatile unsigned char *wipe = (volatile unsigned char *)&reader;
    for (size_t i = 0; i < sizeof(reader); ++i) wipe[i] = 0;
    return message;
}

const char *http_stream_response(HttpRead read, void *context, HttpResponse *response,
                                 HttpSink sink, void *sink_context, size_t limit,
                                 const HttpRange *range, int *io_error)
{
    Reader reader = { .read = read, .context = context, .sink = sink, .sink_context = sink_context };
    *response = (HttpResponse){0};
    const char *message = read_response(&reader, response, NULL, limit, range);
    *io_error = reader.error;
    if (reader.pos != reader.end || message) response->reusable = 0;
    return message;
}
