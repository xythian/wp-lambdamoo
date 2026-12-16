/*
 * Connection-independent session network backend.
 *
 * This is selected with NETWORK_PROTOCOL == NP_SESSION.  A stable edge owns
 * each external connection and opens one authenticated Unix stream per MOO
 * session attachment.
 */

#define _GNU_SOURCE 1

#include "config.h"
#include "options.h"

#include "my-ctype.h"
#include "my-fcntl.h"
#include "my-socket.h"
#include "my-signal.h"
#include "my-stat.h"
#include "my-time.h"
#include "my-unistd.h"

#include "db.h"
#include "eval_vm.h"
#include "list.h"
#include "log.h"
#include "net_mplex.h"
#include "network.h"
#include "server.h"
#include "streams.h"
#include "structures.h"
#include "tasks.h"
#include "utf.h"
#include "utf-ctype.h"
#include "utils.h"

#include "session_protocol.c"

#include <errno.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

/* Where a queued frame takes the output position from, which it is given
 * only when it is first written: until then a data frame can still be
 * dropped to keep the queue bounded without leaving a gap in positions.
 */
enum output_stamp {
    STAMP_NONE,
    STAMP_DATA,			/* OUTPUT: payload bytes 0-7 */
    STAMP_DETACH		/* DETACH: payload bytes 16-23 */
};

typedef struct session_output {
    struct session_output *next;
    unsigned char *buffer;
    size_t length;
    size_t offset;
    size_t data_length;
    enum output_stamp stamp;
    int stamped;
} session_output;

enum closing_state {
    OPEN,
    CLOSE_WRITING,		/* CLOSE queued, writing out what's left */
    CLOSE_DRAINING		/* half-closed, waiting for the edge's EOF */
};

enum settle_state {
    SETTLE_DONE,
    SETTLE_WRITING,		/* writing out queued frames */
    SETTLE_CLOSING		/* half-closed, waiting for the edge's EOF */
};

typedef struct session_handle {
    struct session_handle *next, **prev;
    int fd;
    server_handle shandle;
    int attached;
    enum closing_state closing;	/* see network_close() */
    time_t close_deadline;
    int input_suspended;
    int binary;
    int last_input_was_CR;
    uint8_t kind;		/* enum sp_kind, once attached */
    unsigned char excess_utf[4];
    int excess_utf_count;
    Stream *input;
    char *name;
    Var info;			/* for connection_info() */

    unsigned char header[SP_HEADER_SIZE];
    size_t header_used;
    unsigned char *payload;
    uint32_t payload_length;
    size_t payload_used;
    uint8_t frame_type;

    session_output *output_head;
    session_output **output_tail;
    size_t output_length;
    unsigned output_lines_flushed;	/* dropped since the last notice */
    enum settle_state settle;	/* see settle_handles() */
    uint64_t input_position;
    uint64_t output_position;
    uint64_t output_acked;
} session_handle;

/* The listener named on the command line is the server's Unix socket; every
 * other listener is a TCP port the edge listens on for the server.
 */
typedef struct session_listener {
    struct session_listener *next;
    int fd;			/* the Unix socket, or -1 for an edge port */
    uint16_t port;		/* the edge port, or 0 for the Unix socket */
    int active;
    int tls;
    char *certificate;		/* null for the edge's own or ACME */
    char *key;
    char *acme;			/* comma-separated ACME names, or null */
    uint32_t serial;		/* first LISTENERS naming it, or 0 */
    server_listener slistener;
    char *path;
    char *name;
} session_listener;

/* An open_network_connection() waiting for the edge. */
typedef struct connect_request {
    struct connect_request *next;
    uint32_t id;
    vm task;			/* waiting in open_network_connection() */
    Objid listener;
    char *host;
    uint16_t port;
    uint16_t flags;
    uint32_t timeout;
    time_t deadline;
    int sent;
} connect_request;

#define CONNECT_GRACE 10	/* seconds the edge gets beyond the timeout */
#define CLOSE_DEADLINE 10	/* seconds to write out a closed session */

static session_listener *the_listener;
static session_listener *port_listeners;
static session_handle *all_handles;
static session_handle *control;
static connect_request *requests;
static uint32_t last_request_id;
static uint32_t listeners_serial;	/* of the last LISTENERS sent */
static uint16_t tls_port;	/* -t: the edge's TLS port for #0 */
static int have_edge_user;	/* -u: an edge runs as another user */
static uid_t edge_uid;
static gid_t edge_gid;
#ifdef OUTBOUND_NETWORK
static int outbound_enabled = OUTBOUND_NETWORK;
#endif

static void send_listeners(void);
static void send_requests(void);
static void fail_request(connect_request *r, enum error e);
#ifdef OUTBOUND_NETWORK
static task_enum_action enumerate_requests(task_closure closure, void *data);
#endif

static int
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | NONBLOCK_FLAG) >= 0;
}

/* The edge names the player a session resumes as, so only a process
 * running as the server's own user, or as the edge user -u names, may attach.  The socket directory's
 * permissions are a second guard, not the only one: there is no build
 * without a way to ask the kernel who the peer is.
 */
static int
peer_is_allowed(int fd)
{
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) \
    || defined(__NetBSD__) || defined(__DragonFly__)
    uid_t uid;
    gid_t gid;

    if (getpeereid(fd, &uid, &gid) != 0)
        return 0;
#elif defined(SO_PEERCRED)
    struct ucred credentials;
    socklen_t length = sizeof(credentials);
    uid_t uid;

    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0)
        return 0;
    uid = credentials.uid;
#else
#error "The session network backend needs SO_PEERCRED or getpeereid()"
#endif
    return uid == geteuid() || (have_edge_user && uid == edge_uid);
}

static int
queue_frame(session_handle *h, uint8_t type, const void *payload,
            uint32_t length, size_t data_length)
{
    session_output *output;
    unsigned char *buffer;

    if (!valid_type_and_length(type, length))
        return 0;
    output = malloc(sizeof(*output));
    buffer = malloc(SP_HEADER_SIZE + length);
    if (!output || !buffer) {
        free(output);
        free(buffer);
        return 0;
    }

    put_u32(buffer, SP_MAGIC);
    buffer[4] = SP_VERSION_MAJOR;
    buffer[5] = SP_VERSION_MINOR;
    buffer[6] = type;
    buffer[7] = 0;
    put_u16(buffer + 8, 0);
    put_u32(buffer + 10, length);
    if (length)
        memcpy(buffer + SP_HEADER_SIZE, payload, length);

    output->next = 0;
    output->buffer = buffer;
    output->length = SP_HEADER_SIZE + length;
    output->offset = 0;
    output->data_length = data_length;
    output->stamp = type == SP_OUTPUT ? STAMP_DATA
        : type == SP_DETACH ? STAMP_DETACH : STAMP_NONE;
    output->stamped = 0;
    *h->output_tail = output;
    h->output_tail = &output->next;
    h->output_length += data_length;
    return 1;
}

static void
free_output(session_handle *h)
{
    while (h->output_head) {
        session_output *output = h->output_head;
        h->output_head = output->next;
        free(output->buffer);
        free(output);
    }
}

static int queue_data(session_handle *h, const unsigned char *data,
                      size_t length, int flush_ok);

/* Put the overflow notice ahead of the frame at the head of H's queue, in
 * the stream where the dropped lines would have been.
 */
static int
queue_overflow_notice(session_handle *h)
{
    session_output *rest = h->output_head;
    session_output **rest_tail = h->output_tail;
    size_t rest_length = h->output_length;
    char notice[100];
    unsigned lost = h->output_lines_flushed;

    snprintf(notice, sizeof(notice),
             "\r\n>> Network buffer overflow: %u line%s of output to you "
             "%s been lost <<\r\n",
             lost, lost == 1 ? "" : "s", lost == 1 ? "has" : "have");
    h->output_head = NULL;
    h->output_tail = &h->output_head;
    h->output_length = 0;
    if (!queue_data(h, (const unsigned char *) notice, strlen(notice), 1)) {
        free_output(h);
        h->output_head = rest;
        h->output_tail = rest_tail;
        h->output_length = rest_length;
        return 0;
    }
    *h->output_tail = rest;
    if (rest)
        h->output_tail = rest_tail;
    h->output_length += rest_length;
    h->output_lines_flushed = 0;
    return 1;
}

static void
stamp_output(session_handle *h, session_output *output)
{
    unsigned char *payload = output->buffer + SP_HEADER_SIZE;

    switch (output->stamp) {
    case STAMP_DATA:
        sp_put_u64(payload, h->output_position);
        h->output_position += output->data_length;
        break;
    case STAMP_DETACH:
        sp_put_u64(payload + 16, h->output_position);
        break;
    case STAMP_NONE:
        break;
    }
    output->stamped = 1;
}

static int
push_output(session_handle *h)
{
    while (h->output_head) {
        session_output *output = h->output_head;
        ssize_t count;

        if (!output->stamped) {
            if (output->stamp == STAMP_DATA && h->output_lines_flushed) {
                if (!queue_overflow_notice(h))
                    return 0;
                continue;
            }
            stamp_output(h, output);
        }
        count = write(h->fd, output->buffer + output->offset,
                      output->length - output->offset);

        if (count > 0) {
            output->offset += (size_t) count;
            if (output->offset == output->length) {
                h->output_head = output->next;
                if (!h->output_head)
                    h->output_tail = &h->output_head;
                h->output_length -= output->data_length;
                free(output->buffer);
                free(output);
            }
        } else if (count < 0 && errno == EINTR)
            continue;
        else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 1;
        else
            return 0;
    }
    return 1;
}

#define SETTLE_DEADLINE_MS 5000

static long
monotonic_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Take H one step towards settled: written out and, for a session being
 * detached, closed by the edge.  Returns false if it failed.
 */
static int
settle_step(session_handle *h, int detaching)
{
    unsigned char discard[256];
    ssize_t count;

    if (h->settle == SETTLE_WRITING) {
        if (!push_output(h))
            return 0;
        if (h->output_head)
            return 1;
        if (h == control || !detaching) {
            h->settle = SETTLE_DONE;
            return 1;
        }
        if (shutdown(h->fd, SHUT_WR) < 0)
            return 0;
        h->settle = SETTLE_CLOSING;
    }
    while ((count = read(h->fd, discard, sizeof(discard))) > 0)
        continue;
    if (count == 0)
        h->settle = SETTLE_DONE;
    else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return 0;
    return 1;
}

/* Write out every handle's queued frames and, when DETACHING, wait for the
 * edge to close each session after its DETACH.  All of them share one
 * deadline, so a server with many sessions or a stalled edge still stops
 * promptly.  Returns how many didn't finish.
 */
static unsigned
settle_handles(int detaching)
{
    long deadline = monotonic_ms() + SETTLE_DEADLINE_MS;
    unsigned failed = 0, pending, count = 0;
    struct pollfd *fds;
    session_handle *h;

    for (h = all_handles; h; h = h->next) {
        h->settle = SETTLE_WRITING;
        count++;
    }
    fds = malloc((count ? count : 1) * sizeof(*fds));
    for (;;) {
        long remaining = deadline - monotonic_ms();

        pending = 0;
        for (h = all_handles; h; h = h->next) {
            if (h->settle != SETTLE_DONE && !settle_step(h, detaching)) {
                h->settle = SETTLE_DONE;
                failed++;
            }
            if (h->settle != SETTLE_DONE && fds) {
                fds[pending].fd = h->fd;
                fds[pending].events =
                    h->settle == SETTLE_WRITING ? POLLOUT : POLLIN;
                fds[pending].revents = 0;
            }
            if (h->settle != SETTLE_DONE)
                pending++;
        }
        if (pending == 0)
            break;
        if (remaining <= 0 || !fds) {
            failed += pending;
            break;
        }
        if (poll(fds, pending, (int) remaining) < 0 && errno != EINTR) {
            failed += pending;
            break;
        }
    }
    free(fds);
    return failed;
}


static void
remove_handle(session_handle *h, int notify_server)
{
    if (h == control) {
        connect_request *r, *next;

        control = NULL;
        for (r = requests; r; r = next) {
            next = r->next;
            if (r->sent)
                fail_request(r, E_QUOTA);
        }
    } else if (notify_server && h->attached && !h->closing)
        server_close(h->shandle);
    *h->prev = h->next;
    if (h->next)
        h->next->prev = h->prev;
    close(h->fd);
    free_output(h);
    free(h->payload);
    free_stream(h->input);
    free(h->name);
    free_var(h->info);
    free(h);
}

static int
queue_ack(session_handle *h, uint8_t direction, uint64_t position)
{
    struct sp_ack ack = {direction, position};
    unsigned char payload[SP_ACK_SIZE];

    sp_encode_ack(&ack, payload);
    return queue_frame(h, SP_ACK, payload, sizeof(payload), 0);
}

static int
queue_welcome(session_handle *h, const struct sp_hello *hello)
{
    struct sp_welcome welcome = {
        hello->generation, hello->mode,
        hello->input_position, hello->output_position
    };
    unsigned char payload[SP_WELCOME_SIZE];

    sp_encode_welcome(&welcome, payload);
    return queue_frame(h, SP_WELCOME, payload, sizeof(payload), 0);
}

static int
consume_input(session_handle *h, const unsigned char *buffer, size_t count)
{
    Stream *s = h->input;
    const unsigned char *ptr, *end;

    if (h->excess_utf_count) {
        int needed = clearance_utf(h->excess_utf[0]);
        int available = needed - h->excess_utf_count;
        int take;

        if (available <= 0) {
            /* Not the start of a sequence this build can finish: drop it
             * rather than copy past excess_utf.
             */
            h->excess_utf_count = 0;
            goto rest;
        }
        take = count < (size_t) available ? (int) count : available;
        memcpy(h->excess_utf + h->excess_utf_count, buffer, (size_t) take);
        h->excess_utf_count += take;
        buffer += take;
        count -= (size_t) take;
        if (h->excess_utf_count == needed) {
            const char *p = (const char *) h->excess_utf;
            int c = get_utf(&p);
            if (my_is_printable(c))
                stream_add_utf(s, c);
            h->excess_utf_count = 0;
        }
    }

  rest:
    if (h->binary) {
        stream_add_moobinary_from_raw_bytes(s, (const char *) buffer, count);
        server_receive_line(h->shandle, reset_stream(s));
        h->last_input_was_CR = 0;
        h->excess_utf_count = 0;
        return 1;
    }

    for (ptr = buffer, end = buffer + count;
         ptr < end && ptr + clearance_utf(*ptr) <= end;) {
        int c = get_utf((const char **) &ptr);

        if (my_is_printable(c))
            stream_add_utf(s, c);
#ifdef INPUT_APPLY_BACKSPACE
        else if (c == 0x08 || c == 0x7f)
            stream_delete_utf(s);
#endif
        else if (c == '\r' || (c == '\n' && !h->last_input_was_CR))
            server_receive_line(h->shandle, reset_stream(s));

        h->last_input_was_CR = c == '\r';
    }
    if (ptr < end) {
        h->excess_utf_count = (int) (end - ptr);
        memcpy(h->excess_utf, ptr, (size_t) h->excess_utf_count);
    }
    return 1;
}

static session_listener *
find_port_listener(uint16_t port)
{
    session_listener *l;

    for (l = port_listeners; l; l = l->next)
        if (l->port == port && l->active)
            return l;
    return NULL;
}

static connect_request *
find_request(uint32_t id)
{
    connect_request *r;

    for (r = requests; r; r = r->next)
        if (r->id == id)
            return r;
    return NULL;
}

static void
free_request(connect_request *r)
{
    connect_request **rr;

    for (rr = &requests; *rr; rr = &(*rr)->next)
        if (*rr == r) {
            *rr = r->next;
            break;
        }
    free(r->host);
    free(r);
}

static void
fail_request(connect_request *r, enum error e)
{
    Var v;

    v.type = TYPE_ERR;
    v.v.err = e;
    if (r->task)
        resume_task(r->task, v);
    free_request(r);
}

static int
attach_control(session_handle *h, const struct sp_hello *hello)
{
    if (control || !queue_welcome(h, hello))
        return 0;
    h->attached = 1;
    control = h;
    oklog("SESSION CONTROL: attached on %s\n", h->name);
    send_listeners();
    send_requests();
    return 1;
}

static int
attach_outbound(session_handle *h, const struct sp_hello *hello)
{
    connect_request *r = find_request(hello->request);
    network_handle nh;
    Objid connection;
    Var v;

    if (!r || !r->sent)
        return 0;
    if (!r->task) {
        /* The task that asked for this connection was killed. */
        free_request(r);
        return 0;
    }
    if (!queue_welcome(h, hello))
        return 0;
    nh.ptr = h;
    h->shandle = server_open_connection(r->listener, nh, &connection);
    if (!h->shandle.ptr)
        return 0;
    h->attached = 1;

    v.type = TYPE_OBJ;
    v.v.obj = connection;
    resume_task(r->task, v);
    free_request(r);
    return 1;
}

/* Whether DATABASE names the database this server loaded, which is the
 * only one whose list of connections matches the sessions an edge holds.
 */
static int
loaded_from(const unsigned char database[SP_DATABASE_ID_SIZE])
{
    unsigned char digest[DB_DIGEST_SIZE];

    return db_input_digest(digest)
        && !memcmp(digest, database, SP_DATABASE_ID_SIZE);
}

/* Whether a connection field's string is printable ASCII, which is all an
 * address, a host name or a transport name needs.
 */
static int
field_string_ok(const struct sp_field *field)
{
    uint16_t i;

    for (i = 0; i < field->string_length; i++)
        if (field->string[i] < 0x20 || field->string[i] > 0x7e)
            return 0;
    return 1;
}

static char *
field_string(const struct sp_field *field)
{
    char *s = malloc((size_t) field->string_length + 1);

    if (s) {
        memcpy(s, field->string, field->string_length);
        s[field->string_length] = '\0';
    }
    return s;
}

/* Set H's connection_info() list from HELLO's connection fields, and its
 * connection_name() in the form the TCP backend uses, so database code
 * that reads either sees the same thing behind an edge.
 */
static int
describe_session(session_handle *h, const struct sp_hello *hello)
{
    const unsigned char *cursor = hello->fields;
    const unsigned char *end = hello->fields + hello->fields_length;
    char *host = NULL, *address = NULL;
    Num local_port = 0, remote_port = 0;
    struct sp_field field;
    Var info = new_list(0), v;
    Stream *st;
    int ok = 1;

    if (hello->kind != SP_KIND_CONTROL)
        info = network_info_add_str(info, "direction",
                                    hello->kind == SP_KIND_OUTBOUND
                                    ? "outbound" : "inbound");
    while (ok && sp_next_field(&cursor, end, &field) > 0) {
        if (field.type == SP_FIELD_INTEGER) {
            v.type = TYPE_INT;
            v.v.num = (Num) field.integer;
            if (!strcmp(field.name, "local-port"))
                local_port = v.v.num;
            else if (!strcmp(field.name, "remote-port"))
                remote_port = v.v.num;
        } else if (!field_string_ok(&field)) {
            ok = 0;
            break;
        } else {
            char *value = field_string(&field);

            if (!value) {
                ok = 0;
                break;
            }
            v.type = TYPE_STR;
            v.v.str = str_dup(value);
            if (!strcmp(field.name, "remote-host")) {
                free(host);
                host = value;
            } else if (!strcmp(field.name, "remote-address")) {
                free(address);
                address = value;
            } else
                free(value);
        }
        info = network_info_add(info, field.name, v);
    }

    if (ok) {
        free(h->name);
        st = new_stream(100);
        if (hello->kind == SP_KIND_CONTROL)
            stream_add_string(st, "session control");
        else
            stream_printf(st, "port %"PRIdN" %s %s, port %"PRIdN,
                          local_port,
                          hello->kind == SP_KIND_OUTBOUND ? "to" : "from",
                          host ? host : address, remote_port);
        h->name = strdup(stream_contents(st));
        free_stream(st);
        free_var(h->info);
        h->info = info;
        ok = h->name != NULL;
    } else
        free_var(info);
    free(host);
    free(address);
    return ok;
}

static int
handle_hello(session_handle *h, struct sp_frame *frame)
{
    struct sp_hello hello;
    network_handle nh;
    server_listener sl;
    int bound;

    if (h->attached || sp_decode_hello(frame, &hello) < 0)
        return 0;
    if (hello.mode == SP_MODE_INITIAL
        && (hello.input_position != 0 || hello.output_position != 0
            || !all_zero(hello.database, SP_DATABASE_ID_SIZE)))
        return 0;
    bound = hello.player != INT64_MIN;
    if (bound && hello.mode == SP_MODE_INITIAL)
        return 0;
    if (bound && !loaded_from(hello.database))
        return 0;

    h->kind = hello.kind;
    h->input_position = hello.input_position;
    h->output_position = hello.output_position;
    h->output_acked = hello.output_position;
    if (!describe_session(h, &hello))
        return 0;

    if (hello.kind == SP_KIND_CONTROL)
        return attach_control(h, &hello);
    if (hello.kind == SP_KIND_OUTBOUND && !bound)
        return hello.mode == SP_MODE_INITIAL && attach_outbound(h, &hello);

    /* A new session needs the port it arrived on to be listening; a
     * resumed one is checked against its binding's listener instead.
     */
    sl = the_listener->slistener;
    if (hello.listen_port != 0) {
        session_listener *l = find_port_listener(hello.listen_port);
        if (l)
            sl = l->slistener;
        else if (!bound)
            return 0;
    }

    if (!queue_welcome(h, &hello))
        return 0;

    nh.ptr = h;
    if (!bound)
        h->shandle = server_new_connection(sl, nh, 0);
    else
        h->shandle = server_resume_connection(
            sl, nh, (Objid) hello.player, (Objid) hello.listener,
            hello.mode == SP_MODE_CRASH, hello.kind == SP_KIND_OUTBOUND);
    if (!h->shandle.ptr)
        return 0;
    h->attached = 1;

    if (bound && hello.mode == SP_MODE_CRASH)
        (void) network_send_line(nh,
            "*** Session recovered from a server crash ***", 1);
    return 1;
}

static int
handle_control_frame(session_handle *h)
{
    struct sp_frame frame = {
        h->frame_type, 0, h->payload_length, h->payload
    };
    struct sp_connect_failed failed;
    struct sp_listen_failed listen_failed;
    session_listener *l;
    connect_request *r;

    switch (h->frame_type) {
    case SP_LISTEN_FAILED:
        if (sp_decode_listen_failed(&frame, &listen_failed) < 0)
            return 0;
        errlog("SESSION LISTEN: edge can't %s port %u: %.*s\n",
               listen_failed.code == SP_LISTEN_FAILED_CERTIFICATE
               ? "get a certificate for" : "listen on",
               (unsigned) listen_failed.port,
               (int) listen_failed.reason_length, listen_failed.reason);
        /* As if listen() had failed, so listeners() tells the truth.  The
         * -t port belongs to the command line, not to a listen() call.  A
         * failure answering a LISTENERS sent before this listener was
         * first named is about one unlisten() has already closed.
         */
        l = find_port_listener(listen_failed.port);
        if (l && l->port != tls_port && l->serial
            && l->serial <= listen_failed.serial)
            server_listener_failed(l->slistener);
        return 1;
    case SP_CONNECT_FAILED:
        if (sp_decode_connect_failed(&frame, &failed) < 0)
            return 0;
        r = find_request(failed.request);
        if (r && r->sent) {
            errlog("SESSION CONNECT: %s port %u failed: %.*s\n",
                   r->host, (unsigned) r->port,
                   (int) failed.reason_length, failed.reason);
            fail_request(r, failed.code == SP_FAILED_DESTINATION
                         ? E_INVARG : E_QUOTA);
        }
        return 1;
    case SP_CLOSE:
        return -1;
    default:
        return 0;
    }
}

static int
handle_frame(session_handle *h)
{
    struct sp_frame frame = {
        h->frame_type, 0, h->payload_length, h->payload
    };

    if (!h->attached)
        return h->frame_type == SP_HELLO && handle_hello(h, &frame);
    if (h->kind == SP_KIND_CONTROL)
        return handle_control_frame(h);

    switch (h->frame_type) {
    case SP_INPUT: {
        uint64_t position = sp_get_u64(h->payload);
        size_t length = h->payload_length - 8;

        if (position != h->input_position)
            return 0;
        if (!consume_input(h, h->payload + 8, length))
            return 0;
        h->input_position += length;
        return queue_ack(h, SP_DIR_INPUT, h->input_position);
    }
    case SP_ACK: {
        struct sp_ack ack;
        if (sp_decode_ack(&frame, &ack) < 0
            || ack.direction != SP_DIR_OUTPUT
            || ack.position < h->output_acked
            || ack.position > h->output_position)
            return 0;
        h->output_acked = ack.position;
        return 1;
    }
    case SP_CLOSE:
        return -1;
    default:
        return 0;
    }
}

static int
parse_header(session_handle *h)
{
    if (get_u32(h->header) != SP_MAGIC
        || h->header[4] != SP_VERSION_MAJOR
        || h->header[5] > SP_VERSION_MINOR
        || h->header[7] != 0 || get_u16(h->header + 8) != 0)
        return 0;
    h->frame_type = h->header[6];
    h->payload_length = get_u32(h->header + 10);
    if (!valid_type_and_length(h->frame_type, h->payload_length))
        return 0;
    h->payload = h->payload_length ? malloc(h->payload_length) : NULL;
    if (h->payload_length && !h->payload)
        return 0;
    h->payload_used = 0;
    return 1;
}

/* A closed session's carrier is read only to see the edge close it.
 * Leaving the edge's acknowledgements unread would make closing the
 * descriptor reset the connection, which can discard the CLOSE.
 */
static int
drain_input(session_handle *h)
{
    unsigned char discard[4096];
    ssize_t count;

    while ((count = read(h->fd, discard, sizeof(discard))) > 0)
        continue;
    if (count == 0)
        return 0;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static int finish_close(session_handle *h);

static int
pull_input(session_handle *h)
{
    if (h->closing)
        return drain_input(h);
    for (;;) {
        unsigned char *target;
        size_t wanted;
        ssize_t count;

        /* Suspended input stops at a frame boundary, leaving the rest in
         * the carrier, so the edge feels the backpressure.
         */
        if (h->input_suspended && h->header_used == 0)
            return 1;
        if (h->header_used < SP_HEADER_SIZE) {
            target = h->header + h->header_used;
            wanted = SP_HEADER_SIZE - h->header_used;
        } else {
            target = h->payload + h->payload_used;
            wanted = h->payload_length - h->payload_used;
        }

        if (wanted == 0) {
            int result = handle_frame(h);
            free(h->payload);
            h->payload = NULL;
            h->payload_length = 0;
            h->payload_used = 0;
            h->header_used = 0;
            if (result <= 0)
                return result;
            continue;
        }

        count = read(h->fd, target, wanted);
        if (count > 0) {
            if (h->header_used < SP_HEADER_SIZE) {
                h->header_used += (size_t) count;
                if (h->header_used == SP_HEADER_SIZE && !parse_header(h))
                    return 0;
            } else
                h->payload_used += (size_t) count;
        } else if (count == 0)
            return 0;
        else if (errno == EINTR)
            continue;
        else if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 1;
        else
            return 0;
    }
}

static session_handle *
new_handle(int fd)
{
    session_handle *h = calloc(1, sizeof(*h));

    if (!h)
        return NULL;
    h->fd = fd;
    h->input = new_stream(100);
    h->name = strdup("unattached session");
    h->info = new_list(0);
    h->output_tail = &h->output_head;
    h->next = all_handles;
    h->prev = &all_handles;
    if (all_handles)
        all_handles->prev = &h->next;
    all_handles = h;
    return h;
}

static void
accept_session(void)
{
    int fd = accept(the_listener->fd, NULL, NULL);

    if (fd < 0)
        return;
    if (!peer_is_allowed(fd) || !set_nonblocking(fd) || !new_handle(fd))
        close(fd);
}

const char *
network_protocol_name(void)
{
    return "connection-independent sessions";
}

const char *
network_usage_string(void)
{
    return "[+O|-O] [-t tls-port] [-u edge-user] [session-unix-socket]";
}

int
network_initialize(int argc, char **argv, Var *desc)
{
    const char *path = DEFAULT_CONNECT_FILE;
    int have_path = 0;

    for (; argc > 0; argc--, argv++) {
        if (!strcmp(argv[0], "-t")) {
            char *end;
            unsigned long port;

            if (argc < 2)
                return 0;
            port = strtoul(argv[1], &end, 10);
            if (*end || port < 1 || port > 65535)
                return 0;
            tls_port = (uint16_t) port;
            oklog("CMDLINE: Edge TLS port = %lu\n", port);
            argc--, argv++;
        } else if (!strcmp(argv[0], "-u")) {
            struct passwd *pw;

            if (argc < 2)
                return 0;
            pw = getpwnam(argv[1]);
            if (!pw) {
                errlog("CMDLINE: No user %s for -u\n", argv[1]);
                return 0;
            }
            have_edge_user = 1;
            edge_uid = pw->pw_uid;
            edge_gid = pw->pw_gid;
            oklog("CMDLINE: Edge user = %s (uid %lu, gid %lu)\n", argv[1],
                  (unsigned long) edge_uid, (unsigned long) edge_gid);
            argc--, argv++;
        } else if ((argv[0][0] == '+' || argv[0][0] == '-')
            && argv[0][1] == 'O' && argv[0][2] == '\0') {
#ifdef OUTBOUND_NETWORK
            outbound_enabled = argv[0][0] == '+';
#else
            if (argv[0][0] == '+')
                oklog("CMDLINE: *** Ignoring %s (outbound network not "
                      "supported)\n", argv[0]);
#endif
        } else if (have_path)
            return 0;
        else {
            path = argv[0];
            have_path = 1;
        }
    }
#ifdef OUTBOUND_NETWORK
    oklog("CMDLINE: Outbound network connections %s.\n",
          outbound_enabled ? "enabled" : "disabled");
#endif
    desc->type = TYPE_STR;
    desc->v.str = str_dup(path);
    signal(SIGPIPE, SIG_IGN);
#ifdef OUTBOUND_NETWORK
    register_task_queue(enumerate_requests);
#endif
    return 1;
}

static void
free_port_listener(session_listener *l)
{
    free(l->name);
    free(l->certificate);
    free(l->key);
    free(l->acme);
    free(l);
}

static session_listener *
new_port_listener(server_listener sl, uint16_t port)
{
    session_listener *l = calloc(1, sizeof(*l));
    char buffer[32];

    if (!l)
        return NULL;
    snprintf(buffer, sizeof(buffer), "port %u", (unsigned) port);
    l->name = strdup(buffer);
    if (!l->name) {
        free(l);
        return NULL;
    }
    l->fd = -1;
    l->port = port;
    l->slistener = sl;
    l->next = port_listeners;
    port_listeners = l;
    return l;
}

static enum error
make_port_listener(server_listener sl, Var desc, network_listener *nl,
                   Var *canon, const char **name)
{
    session_listener *l;

    if (desc.type != TYPE_INT)
        return E_TYPE;
    /* The edge chooses no ports, so the port must be given. */
    if (desc.v.num < 1 || desc.v.num > 65535)
        return E_INVARG;
    for (l = port_listeners; l; l = l->next)
        if (l->port == desc.v.num)
            return E_INVARG;

    l = new_port_listener(sl, (uint16_t) desc.v.num);
    if (!l)
        return E_QUOTA;
    nl->ptr = l;
    *canon = var_ref(desc);
    *name = l->name;
    return E_NONE;
}

int
network_set_listener_tls(network_listener nl, const char *certificate,
                         const char *key, const char *acme)
{
    session_listener *l = nl.ptr;

    if (l->fd >= 0 || !certificate != !key || (acme && certificate))
        return 0;
    l->tls = 1;
    if (certificate) {
        l->certificate = strdup(certificate);
        l->key = strdup(key);
        if (!l->certificate || !l->key)
            return 0;
    }
    if (acme && !(l->acme = strdup(acme)))
        return 0;
    return 1;
}

/* The socket is the server's user's alone, unless -u names an edge user:
 * then that user's primary group may connect too, which needs the server's
 * user to be in that group, and peer_is_allowed() still admits only the two
 * users.
 */
static int
set_socket_access(const char *path)
{
    if (!have_edge_user)
        return chmod(path, 0600) == 0;
    if (chown(path, (uid_t) -1, edge_gid) < 0) {
        log_perror("Giving the session socket to the edge user's group");
        return 0;
    }
    return chmod(path, 0660) == 0;
}

enum error
network_make_listener(server_listener sl, Var desc, network_listener *nl,
                      Var *canon, const char **name)
{
    struct sockaddr_un address;
    session_listener *listener;
    int fd;

    if (the_listener)
        return make_port_listener(sl, desc, nl, canon, name);
    if (desc.type != TYPE_STR
        || strlen(desc.v.str) >= sizeof(address.sun_path))
        return E_INVARG;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return E_QUOTA;

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, desc.v.str, strlen(desc.v.str) + 1);
    unlink(desc.v.str);
    if (bind(fd, (struct sockaddr *) &address, sizeof(address)) < 0
        || !set_socket_access(desc.v.str) || !set_nonblocking(fd)) {
        close(fd);
        return E_QUOTA;
    }

    listener = calloc(1, sizeof(*listener));
    if (!listener) {
        close(fd);
        return E_QUOTA;
    }
    listener->fd = fd;
    listener->slistener = sl;
    listener->path = strdup(desc.v.str);
    listener->name = listener->path;
    the_listener = listener;
    if (tls_port) {
        session_listener *l = new_port_listener(sl, tls_port);

        if (l) {
            l->tls = 1;
            l->active = 1;
        }
    }
    nl->ptr = listener;
    canon->type = TYPE_STR;
    canon->v.str = str_dup(desc.v.str);
    *name = listener->name;
    return E_NONE;
}

int
network_listen(network_listener nl)
{
    session_listener *listener = nl.ptr;

    if (listener->fd < 0) {
        listener->active = 1;
        send_listeners();
        return 1;
    }
    return listen(listener->fd, 128) == 0;
}

static void
send_listeners(void)
{
    struct sp_listen listens[SP_MAX_LISTENERS];
    unsigned count = 0;
    session_listener *l;
    unsigned char *payload;
    uint32_t length;

    if (!control)
        return;
    if (++listeners_serial == 0)
        listeners_serial = 1;
    for (l = port_listeners; l && count < SP_MAX_LISTENERS; l = l->next)
        if (l->active) {
            if (!l->serial)
                l->serial = listeners_serial;
            listens[count].port = l->port;
            listens[count].flags = (l->tls ? SP_LISTEN_TLS : 0)
                | (l->acme ? SP_LISTEN_ACME : 0);
            listens[count].certificate = l->certificate;
            listens[count].key = l->key;
            listens[count].acme = l->acme;
            count++;
        }
    if (sp_encode_listeners(listeners_serial, listens, count,
                            &payload, &length) < 0) {
        errlog("SESSION: Can't tell the edge which ports to listen on\n");
        return;
    }
    (void) queue_frame(control, SP_LISTENERS, payload, length, 0);
    free(payload);
}

static void
send_requests(void)
{
    connect_request *r;

    if (!control)
        return;
    for (r = requests; r; r = r->next) {
        struct sp_connect connect = {
            r->id, r->port, r->flags, r->timeout,
            (uint16_t) strlen(r->host), (const unsigned char *) r->host
        };
        unsigned char *payload;
        uint32_t length;

        if (r->sent || sp_encode_connect(&connect, &payload, &length) < 0)
            continue;
        if (queue_frame(control, SP_CONNECT, payload, length, 0))
            r->sent = 1;
        free(payload);
    }
}

#ifdef OUTBOUND_NETWORK

enum error
network_request_connection(Var arglist, Objid listener, int tls,
                           int timeout, uint32_t *id)
{
    connect_request *r;
    const char *host;
    Num port;

    if (!outbound_enabled)
        return E_PERM;
    if (arglist.v.list[0].v.num != 2)
        return E_ARGS;
    if (arglist.v.list[1].type != TYPE_STR
        || arglist.v.list[2].type != TYPE_INT)
        return E_TYPE;
    host = arglist.v.list[1].v.str;
    port = arglist.v.list[2].v.num;
    if (port < 1 || port > 65535 || host[0] == '\0'
        || strlen(host) > SP_MAX_CONTROL - SP_CONNECT_FIXED_SIZE)
        return E_INVARG;

    r = calloc(1, sizeof(*r));
    if (!r || !(r->host = strdup(host))) {
        free(r);
        return E_QUOTA;
    }
    do
        r->id = ++last_request_id;
    while (r->id == 0 || find_request(r->id));
    r->listener = listener;
    r->port = (uint16_t) port;
    r->flags = tls ? SP_CONNECT_TLS : 0;
    r->timeout = timeout > 0 ? (uint32_t) timeout : 0;
    r->deadline = time(0) + r->timeout + CONNECT_GRACE;
    r->next = requests;
    requests = r;
    send_requests();
    *id = r->id;
    return E_NONE;
}

void
network_request_task(uint32_t id, vm task)
{
    connect_request *r = find_request(id);

    if (r)
        r->task = task;
}

/* Tasks waiting for the edge are an external task queue, as tasks in
 * read() are part of their connection's queue: queued_tasks() lists them
 * and kill_task() can kill them, but they aren't written to the database
 * and resume() can't wake them.
 */
static task_enum_action
enumerate_requests(task_closure closure, void *data)
{
    connect_request *r;

    for (r = requests; r; r = r->next)
        if (r->task) {
            task_enum_action action = (*closure) (r->task, "connecting",
                                                  data);

            if (action == TEA_KILL)
                r->task = NULL;
            if (action != TEA_CONTINUE)
                return action;
        }
    return TEA_CONTINUE;
}

#endif /* OUTBOUND_NETWORK */

static void
expire_requests(void)
{
    time_t now = time(0);
    connect_request *r, *next;

    for (r = requests; r; r = next) {
        next = r->next;
        if (now >= r->deadline) {
            errlog("SESSION CONNECT: %s port %u timed out\n",
                   r->host, (unsigned) r->port);
            fail_request(r, E_INVARG);
        }
    }
}

/* Drop the oldest output the edge hasn't been sent yet until NEEDED more
 * bytes fit under MAX_QUEUED_OUTPUT, as the TCP backend does, counting
 * what was lost for the notice push_output() sends in its place.
 */
static void
drop_oldest_output(session_handle *h, size_t needed)
{
    session_output **p = &h->output_head;

    while (*p && h->output_length + needed > MAX_QUEUED_OUTPUT) {
        session_output *output = *p;

        if (output->stamp != STAMP_DATA || output->stamped) {
            p = &output->next;
            continue;
        }
        *p = output->next;
        if (!*p)
            h->output_tail = p;
        h->output_length -= output->data_length;
        h->output_lines_flushed++;
        free(output->buffer);
        free(output);
    }
}

static int
queue_data(session_handle *h, const unsigned char *data, size_t length,
           int flush_ok)
{
    while (length) {
        size_t chunk = length > SP_MAX_DATA ? SP_MAX_DATA : length;
        unsigned char *payload;

        if (h->output_length != 0
            && h->output_length + chunk > MAX_QUEUED_OUTPUT) {
            (void) push_output(h);
            if (h->output_length + chunk > MAX_QUEUED_OUTPUT) {
                if (!flush_ok)
                    return 0;
                drop_oldest_output(h, chunk);
            }
        }
        payload = malloc(chunk + 8);
        if (!payload)
            return 0;
        memset(payload, 0, 8);
        memcpy(payload + 8, data, chunk);
        if (!queue_frame(h, SP_OUTPUT, payload, (uint32_t) chunk + 8, chunk)) {
            free(payload);
            return 0;
        }
        free(payload);
        data += chunk;
        length -= chunk;
    }
    return 1;
}

int
network_send_line(network_handle nh, const char *line, int flush_ok)
{
    session_handle *h = nh.ptr;
    size_t length = strlen(line);
    unsigned char *buffer = malloc(length + 2);
    int result;

    if (!buffer)
        return 0;
    memcpy(buffer, line, length);
    buffer[length] = '\r';
    buffer[length + 1] = '\n';
    result = queue_data(h, buffer, length + 2, flush_ok);
    free(buffer);
    return result;
}

int
network_send_bytes(network_handle nh, const char *buffer, size_t buflen,
                   int flush_ok)
{
    return queue_data(nh.ptr, (const unsigned char *) buffer, buflen, flush_ok);
}

int
network_buffered_output_length(network_handle nh)
{
    session_handle *h = nh.ptr;
    return h->output_length > INT_MAX ? INT_MAX : (int) h->output_length;
}

void
network_suspend_input(network_handle nh)
{
    ((session_handle *) nh.ptr)->input_suspended = 1;
}

void
network_resume_input(network_handle nh)
{
    ((session_handle *) nh.ptr)->input_suspended = 0;
}

void
network_set_connection_binary(network_handle nh, int binary)
{
    ((session_handle *) nh.ptr)->binary = binary;
}

/* A line of input not yet ended, with the CR and the start of a UTF-8
 * sequence consume_input() may be carrying, so a session that resumes
 * from the database recording it goes on where it stopped.
 */
Var
network_connection_state(network_handle nh, Var state)
{
    session_handle *h = nh.ptr;
    Var partial = new_list(3), bytes = new_list(h->excess_utf_count);
    int i;

    for (i = 0; i < h->excess_utf_count; i++) {
        bytes.v.list[i + 1].type = TYPE_INT;
        bytes.v.list[i + 1].v.num = h->excess_utf[i];
    }
    partial.v.list[1].type = TYPE_STR;
    partial.v.list[1].v.str = str_dup(stream_contents(h->input));
    partial.v.list[2].type = TYPE_INT;
    partial.v.list[2].v.num = h->last_input_was_CR;
    partial.v.list[3] = bytes;
    return network_info_add(state, "partial-input", partial);
}

/* Whether bytes, saved by network_connection_state(), are the unfinished
 * start of a character this build reads as more than one byte: a lead byte,
 * then continuation bytes, fewer than the character needs.  A dump from a
 * build that splits characters differently can hold anything else.
 */
static int
partial_utf_is_valid(Var bytes)
{
    Num n = bytes.v.list[0].v.num, i;
    uint8_t lead;

    if (n == 0)
        return 1;
    lead = (uint8_t) bytes.v.list[1].v.num;
    if (lead < 0xc0 || (size_t) n >= clearance_utf(lead))
        return 0;
    for (i = 2; i <= n; i++)
        if (bytes.v.list[i].v.num > 0xbf)
            return 0;
    return 1;
}

void
network_restore_connection_state(network_handle nh, Var state)
{
    session_handle *h = nh.ptr;
    Var partial, bytes;
    int i;

    if (!network_info_find(state, "partial-input", &partial)
        || partial.type != TYPE_LIST || partial.v.list[0].v.num != 3
        || partial.v.list[1].type != TYPE_STR
        || partial.v.list[3].type != TYPE_LIST
        || partial.v.list[3].v.list[0].v.num > 3)
        return;
    bytes = partial.v.list[3];
    for (i = 1; i <= bytes.v.list[0].v.num; i++)
        if (bytes.v.list[i].type != TYPE_INT
            || bytes.v.list[i].v.num < 0x80 || bytes.v.list[i].v.num > 0xff)
            return;
    reset_stream(h->input);
    stream_add_string(h->input, partial.v.list[1].v.str);
    h->last_input_was_CR = is_true(partial.v.list[2]);
    h->excess_utf_count = 0;
    if (!partial_utf_is_valid(bytes))
        return;
    h->excess_utf_count = (int) bytes.v.list[0].v.num;
    for (i = 0; i < h->excess_utf_count; i++)
        h->excess_utf[i] = (unsigned char) bytes.v.list[i + 1].v.num;
}

void
network_set_connection_player(network_handle nh, Objid player, Objid listener)
{
    session_handle *h = nh.ptr;
    struct sp_bind bind = {(int64_t) player, (int64_t) listener};
    unsigned char payload[SP_BIND_SIZE];

    sp_encode_bind(&bind, payload);
    (void) queue_frame(h, SP_BIND, payload, sizeof(payload), 0);
}

#define NETWORK_CO_TABLE(DEFINE, nh, value, _)
    /* No carrier-specific connection options. */

#define WAIT_ERROR_LOG_INTERVAL 60	/* seconds */

static unsigned wait_failures = 0;	/* consecutive failed waits */
static time_t wait_failure_logged;

static int
fd_is_closed(int fd)
{
    return fd >= 0 && fcntl(fd, F_GETFD) < 0 && errno == EBADF;
}

/* Drop the listener and sessions whose descriptors were closed out from
 * under us, so that the next wait can succeed.
 */
static int
drop_closed_fds(void)
{
    session_handle *h, *next;
    int count = 0;

    if (the_listener && fd_is_closed(the_listener->fd)) {
        errlog("SESSION: Listener descriptor %d was closed out from under "
               "us; no longer accepting sessions\n", the_listener->fd);
        the_listener->fd = -1;
        count++;
    }
    for (h = all_handles; h; h = next) {
        next = h->next;
        if (fd_is_closed(h->fd)) {
            errlog("SESSION: Session descriptor %d was closed out from "
                   "under us; closing it\n", h->fd);
            h->fd = -1;
            remove_handle(h, 1);
            count++;
        }
    }
    return count;
}

/* A failed wait returns immediately, so a failure that persists would
 * otherwise spin the server and flood the log.  Log at most once per
 * WAIT_ERROR_LOG_INTERVAL, and stand in for the wait we didn't get.
 */
static void
wait_failed(int err, int timeout)
{
    time_t now = time(0);
    int dropped = err == EBADF ? drop_closed_fds() : 0;

    wait_failures++;
    if (wait_failures == 1
        || now - wait_failure_logged >= WAIT_ERROR_LOG_INTERVAL) {
        errlog("NETWORK: Waiting for network I/O: %s "
               "(%u consecutive failure%s)\n", strerror(err),
               wait_failures, wait_failures == 1 ? "" : "s");
        wait_failure_logged = now;
    }
    if (!dropped && timeout > 0)
        sleep(timeout);
}

static void
wait_succeeded(void)
{
    if (wait_failures > 0) {
        oklog("NETWORK: Waiting for network I/O works again after "
              "%u consecutive failure%s\n",
              wait_failures, wait_failures == 1 ? "" : "s");
        wait_failures = 0;
    }
}

int
network_process_io(int timeout)
{
    session_handle *h, *next;

    if (requests) {
        expire_requests();
        if (timeout > 1)
            timeout = 1;
    }
    mplex_clear();
    if (the_listener && the_listener->fd >= 0)
        mplex_add_reader(the_listener->fd);
    for (h = all_handles; h; h = h->next) {
        if (!h->input_suspended || h->closing)
            mplex_add_reader(h->fd);
        if (h->output_head)
            mplex_add_writer(h->fd);
    }

    switch (mplex_wait(timeout)) {
    case -1:
        wait_failed(errno, timeout);
        return 0;
    case 1:
        wait_succeeded();
        return 0;
    default:
        wait_succeeded();
        break;
    }
    if (the_listener && the_listener->fd >= 0
        && mplex_is_readable(the_listener->fd))
        accept_session();

    for (h = all_handles; h; h = next) {
        int okay = 1;
        next = h->next;
        if (mplex_is_readable(h->fd)) {
            int result = pull_input(h);
            if (result <= 0) {
                remove_handle(h, 1);
                continue;
            }
        }
        if (mplex_is_writable(h->fd))
            okay = push_output(h);
        if (okay && h->closing == CLOSE_WRITING && !h->output_head)
            okay = finish_close(h);
        if (!okay || (h->closing && time(0) >= h->close_deadline))
            remove_handle(h, 1);
    }
    return 1;
}

const char *
network_connection_name(network_handle nh)
{
    return ((session_handle *) nh.ptr)->name;
}

Var
network_connection_info(network_handle nh)
{
    return var_ref(((session_handle *) nh.ptr)->info);
}

static int
finish_close(session_handle *h)
{
    h->closing = CLOSE_DRAINING;
    return shutdown(h->fd, SHUT_WR) == 0;
}

/* The server is done with the session, but its last output and the CLOSE
 * still have to reach the edge, which would otherwise see the carrier end
 * without a CLOSE, take it for a crash and attach the session again.  So
 * the handle stays until they're written and the edge has closed its end,
 * or CLOSE_DEADLINE passes.
 */
void
network_close(network_handle nh)
{
    session_handle *h = nh.ptr;

    if (!queue_frame(h, SP_CLOSE, NULL, 0, 0) || !push_output(h)) {
        remove_handle(h, 0);
        return;
    }
    h->closing = CLOSE_WRITING;
    h->close_deadline = time(0) + CLOSE_DEADLINE;
    if (!h->output_head && !finish_close(h))
        remove_handle(h, 0);
}

void
network_close_listener(network_listener nl)
{
    session_listener *listener = nl.ptr;

    if (!listener)
        return;
    if (listener != the_listener) {
        session_listener **ll;

        for (ll = &port_listeners; *ll; ll = &(*ll)->next)
            if (*ll == listener) {
                *ll = listener->next;
                break;
            }
        if (listener->active)
            send_listeners();
        free_port_listener(listener);
        return;
    }
    close(listener->fd);
    unlink(listener->path);
    free(listener->path);
    free(listener);
    the_listener = NULL;
}

/* Send every session DETACH naming the dump just written, so that a
 * server loading exactly that dump can resume them.  Without a dump
 * there is nothing to resume from, so nothing is sent and the edge sees
 * a crash.  Returns false in that case.
 */
static int
detach_sessions(uint8_t mode)
{
    struct sp_detach detach;
    session_handle *h;
    unsigned failed;

    memset(&detach, 0, sizeof(detach));
    if (!db_dump_digest(detach.database)) {
        errlog("SESSION DETACH: no database was written, so sessions "
               "can't be resumed\n");
        return 0;
    }
    detach.mode = mode;
    for (h = all_handles; h; h = h->next) {
        unsigned char payload[SP_DETACH_SIZE];

        if (h == control)
            continue;	/* the edge keeps its ports open for the next server */
        if (h->closing)
            continue;	/* already ended with CLOSE */
        detach.input_position = h->input_position;
        sp_encode_detach(&detach, payload);
        if (!queue_frame(h, SP_DETACH, payload, sizeof(payload), 0))
            errlog("SESSION DETACH: out of memory queueing DETACH\n");
    }
    failed = settle_handles(1);
    if (failed)
        errlog("SESSION DETACH: %u session%s didn't finish detaching\n",
               failed, failed == 1 ? "" : "s");
    return 1;
}

void
network_detach_after_panic(void)
{
    (void) detach_sessions(SP_MODE_CRASH);
}

void
network_shutdown(void)
{
    if (!detach_sessions(SP_MODE_GRACEFUL))
        (void) settle_handles(0);
    while (all_handles)
        remove_handle(all_handles, 0);
    if (the_listener) {
        network_listener nl;
        nl.ptr = the_listener;
        network_close_listener(nl);
    }
}
