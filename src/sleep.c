#define _GNU_SOURCE
#include "lua.h"
#include "lualib.h"
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <signal.h>

int vlm___sleep(lua_State *L) {
    double time = luaL_checknumber(L, 1);
    usleep((useconds_t)(time*1000000));

    return 0;
}

int vlm___time(lua_State *L) {
    struct timeval tv;

    gettimeofday(&tv,NULL);
    lua_pushnumber(L, ((double)tv.tv_sec)+((double)tv.tv_usec/1000000));
    return 1;
}

// The child and the parent exchange frames through a socket pair:
// size_t payload length, then a FRAME_* byte. A message continues with one value,
// a result with int value count and values. The result is the last frame of a child.
// A value is its type byte plus data. A table is key/value pairs ended by a nil key.
#define MAX_DEPTH 100

enum { FRAME_ERROR, FRAME_OK, FRAME_MESSAGE };

typedef struct {
    char *data;
    size_t size, capacity;
} Writer;

static void put(Writer *w, const void *data, size_t size) {
    if(w->size + size > w->capacity) {
        w->capacity = (w->size + size) * 2;
        w->data = realloc(w->data, w->capacity);
        if(!w->data) abort();
    }
    if(size) memcpy(w->data + w->size, data, size);
    w->size += size;
}

// Returns NULL, or the reason why the value cannot be sent
static const char *encode(lua_State *L, int idx, Writer *w, const void **parents, int depth) {
    idx = lua_absindex(L, idx);
    char type = lua_type(L, idx);
    put(w, &type, 1);

    switch(type) {
    case LUA_TNIL:
        return NULL;
    case LUA_TBOOLEAN: {
        char value = lua_toboolean(L, idx);
        put(w, &value, 1);
        return NULL;
    }
    case LUA_TNUMBER: {
        double value = lua_tonumber(L, idx);
        put(w, &value, sizeof(value));
        return NULL;
    }
    case LUA_TVECTOR:
        put(w, lua_tovector(L, idx), sizeof(float) * LUA_VECTOR_SIZE);
        return NULL;
    case LUA_TSTRING:
    case LUA_TBUFFER: {
        size_t size;
        const void *data = type == LUA_TSTRING ? lua_tolstring(L, idx, &size) : lua_tobuffer(L, idx, &size);
        put(w, &size, sizeof(size));
        put(w, data, size);
        return NULL;
    }
    case LUA_TTABLE: {
        const void *self = lua_topointer(L, idx);
        for(int i = 0; i < depth; i++)
            if(parents[i] == self) return "cannot pass a cyclic table through truethread";
        if(depth == MAX_DEPTH) return "table passed through truethread is nested too deeply";
        parents[depth] = self;

        if(!lua_checkstack(L, 3)) return "stack overflow while passing a table through truethread";
        lua_pushnil(L);
        while(lua_next(L, idx)) {
            const char *err = encode(L, -2, w, parents, depth + 1);
            if(!err) err = encode(L, -1, w, parents, depth + 1);
            if(err) return err;
            lua_pop(L, 1);
        }
        char end = LUA_TNIL;
        put(w, &end, 1);
        return NULL;
    }
    case LUA_TFUNCTION:
        return "cannot pass a function through truethread";
    case LUA_TTHREAD:
        return "cannot pass a coroutine through truethread";
    default:
        return "cannot pass userdata or other native values through truethread";
    }
}

static void take(const char **p, void *out, size_t size) {
    memcpy(out, *p, size);
    *p += size;
}

static void decode(lua_State *L, const char **p) {
    luaL_checkstack(L, 3, "truethread result");
    char type = *(*p)++;

    switch(type) {
    case LUA_TNIL:
        lua_pushnil(L);
        break;
    case LUA_TBOOLEAN:
        lua_pushboolean(L, *(*p)++);
        break;
    case LUA_TNUMBER: {
        double value;
        take(p, &value, sizeof(value));
        lua_pushnumber(L, value);
        break;
    }
    case LUA_TVECTOR: {
        float v[LUA_VECTOR_SIZE];
        take(p, v, sizeof(v));
#if LUA_VECTOR_SIZE == 4
        lua_pushvector(L, v[0], v[1], v[2], v[3]);
#else
        lua_pushvector(L, v[0], v[1], v[2]);
#endif
        break;
    }
    case LUA_TSTRING:
    case LUA_TBUFFER: {
        size_t size;
        take(p, &size, sizeof(size));
        if(type == LUA_TSTRING) lua_pushlstring(L, *p, size);
        else memcpy(lua_newbuffer(L, size), *p, size);
        *p += size;
        break;
    }
    case LUA_TTABLE:
        lua_newtable(L);
        for(;;) {
            decode(L, p);
            if(lua_isnil(L, -1)) break;
            decode(L, p);
            lua_rawset(L, -3);
        }
        lua_pop(L, 1);
        break;
    }
}

typedef struct Handle {
    int fd;
    size_t length;   // payload length, valid once header == sizeof(length)
    size_t header;   // received header bytes
    size_t received; // received payload bytes
    char *data;
    Writer out;      // frames to send
    size_t sent;     // bytes of out already sent
    int broken;      // the other side does not read anymore
    struct Handle *next;
} Handle;

// Handles of all children of this process
static Handle *handles = NULL;

// Connection of a child to its parent
static Handle parent = { .fd = -1 };
static int in_child = 0;

static void handle_close(Handle *h) {
    if(h->fd >= 0) close(h->fd);
    free(h->data);
    free(h->out.data);
    *h = (Handle){ .fd = -1, .next = h->next };
}

static void handle_free(lua_State *L, void *ptr) {
    handle_close(ptr);
    for(Handle **h = &handles; *h; h = &(*h)->next) {
        if(*h == ptr) {
            *h = (*h)->next;
            break;
        }
    }
}

// nil means the parent of this process
static Handle *check_handle(lua_State *L) {
    if(lua_isnoneornil(L, 1)) {
        if(!in_child) luaL_error(L, "task.parent works only inside of task.truethread() function");
        return &parent;
    }
    Handle *h = lua_touserdata(L, 1);
    if(!h) luaL_typeerror(L, 1, "truethread handle");
    return h;
}

static size_t frame_begin(Handle *h, char kind) {
    size_t start = h->out.size, length = 0;
    put(&h->out, &length, sizeof(length));
    put(&h->out, &kind, 1);
    return start;
}

static void frame_end(Handle *h, size_t start) {
    size_t length = h->out.size - start - sizeof(length);
    memcpy(h->out.data + start, &length, sizeof(length));
}

typedef enum { CLOSED, PENDING, DONE } Status;

// PENDING is possible only on the parent side, where the socket does not block
static Status flush(Handle *h) {
    if(h->fd < 0 || h->broken) return CLOSED;

    while(h->sent < h->out.size) {
        ssize_t n = send(h->fd, h->out.data + h->sent, h->out.size - h->sent, MSG_NOSIGNAL);
        if(n < 0 && errno == EINTR) continue;
        if(n < 0 && errno == EAGAIN) return PENDING;
        if(n < 0) {
            // Do not close: a result may still wait to be read
            h->broken = 1;
            break;
        }
        h->sent += n;
    }
    free(h->out.data);
    h->out = (Writer){0};
    h->sent = 0;
    return h->broken ? CLOSED : DONE;
}

// Receives one frame into h->data
static Status receive(Handle *h) {
    while(h->fd >= 0) {
        int in_header = h->header < sizeof(h->length);
        char *to = in_header ? (char *)&h->length + h->header : h->data + h->received;
        size_t left = in_header ? sizeof(h->length) - h->header : h->length - h->received;

        ssize_t n = read(h->fd, to, left);
        if(n < 0 && errno == EINTR) continue;
        if(n < 0 && errno == EAGAIN) return PENDING;
        if(n <= 0) break;

        if(!in_header) {
            h->received += n;
            if(h->received == h->length) return DONE;
        } else if((h->header += n) == sizeof(h->length)) {
            h->data = malloc(h->length);
            if(!h->data) break;
        }
    }
    return CLOSED;
}

int setsig = 0;
// __fork(f, ...) -> handle
int vlm___fork(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    int nargs = lua_gettop(L) - 1;

    if(!setsig) {
        setsig = 1;
        signal(SIGCHLD, SIG_IGN);
    }

    Handle *h = lua_newuserdatadtor(L, sizeof(Handle), handle_free);
    *h = (Handle){ .fd = -1, .next = handles };
    handles = h;
    lua_insert(L, 1);

    int fds[2];
    int failed = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds);
    if(failed && (errno == EMFILE || errno == ENFILE)) {
        // Unused futures keep their sockets open until they are collected
        lua_gc(L, LUA_GCCOLLECT, 0);
        failed = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds);
    }
    if(failed) luaL_error(L, "Failed to create truethread socket: %s", strerror(errno));

    lua_State *NL = lua_newthread(L);
    lua_insert(L, 1);
    luaL_checkstack(NL, nargs + 1, "truethread arguments");
    lua_xmove(L, NL, nargs + 1);

    pid_t pid = fork();
    if(pid != 0) {
        int err = errno;
        close(fds[1]);
        h->fd = fds[0];
        if(pid < 0) luaL_error(L, "Failed to start truethread: %s", strerror(err));
        fcntl(h->fd, F_SETFL, O_NONBLOCK);
        return 1;
    }

    close(fds[0]);
    // Inherited copies would hide from the other processes that a connection is closed
    for(Handle *other = handles; other; other = other->next) handle_close(other);
    handle_close(&parent);
    parent.fd = fds[1];
    in_child = 1;

    int status = lua_resume(NL, 0, nargs);
    char ok = status == LUA_OK;
    int count = ok ? lua_gettop(NL) : 1;
    if(status == LUA_YIELD || status == LUA_BREAK) {
        lua_settop(NL, 0);
        lua_pushstring(NL, "attempt to yield from truethread");
    }
    if(!ok) {
        // lua_tostring converts numbers in place, so print a copy
        lua_pushvalue(NL, -1);
        const char *message = lua_tostring(NL, -1);
        printf("[TRUETHREAD ERROR]: %s", message ? message : luaL_typename(NL, -1));
        lua_pop(NL, 1);
    }

    const void *parents[MAX_DEPTH];
    const char *err = NULL;
    int first = lua_gettop(NL) - count + 1;
    size_t start = frame_begin(&parent, ok ? FRAME_OK : FRAME_ERROR);
    put(&parent.out, &count, sizeof(count));
    for(int i = 0; i < count && !err; i++)
        err = encode(NL, first + i, &parent.out, parents, 0);

    if(err) {
        parent.out.size = start;
        count = 1;
        frame_begin(&parent, FRAME_ERROR);
        put(&parent.out, &count, sizeof(count));
        lua_settop(NL, 0);
        lua_pushstring(NL, err);
        encode(NL, -1, &parent.out, parents, 0);
    }
    frame_end(&parent, start);
    flush(&parent);
    exit(0);
}

static int push_status(lua_State *L, Status status) {
    if(status == PENDING) lua_pushnil(L);
    else lua_pushboolean(L, status == DONE);
    return 1;
}

// __write(handle, value) -> true when sent, false when the other side is gone, nil when __flush must finish it
int vlm___write(lua_State *L) {
    Handle *h = check_handle(L);
    if(lua_isnoneornil(L, 2)) luaL_error(L, "cannot send nil through truethread");
    if(h->fd < 0 || h->broken) return push_status(L, CLOSED);

    const void *parents[MAX_DEPTH];
    size_t start = frame_begin(h, FRAME_MESSAGE);
    const char *err = encode(L, 2, &h->out, parents, 0);
    if(err) {
        h->out.size = start;
        luaL_error(L, "%s", err);
    }
    frame_end(h, start);
    return push_status(L, flush(h));
}

// __flush(handle) -> same as __write
int vlm___flush(lua_State *L) {
    return push_status(L, flush(check_handle(L)));
}

// __read(handle) -> nothing when there is no complete frame, or "message", value, or "result", ok, ...
int vlm___read(lua_State *L) {
    Handle *h = check_handle(L);
    // Finishes a message whose sender was cancelled
    flush(h);

    Status status = receive(h);
    if(status == PENDING) return 0;
    if(status == CLOSED) {
        handle_close(h);
        lua_pushstring(L, "result");
        lua_pushboolean(L, 0);
        lua_pushstring(L, "truethread ended without a result");
        return 3;
    }

    const char *p = h->data;
    char kind = *p++;
    if(kind == FRAME_MESSAGE) {
        lua_pushstring(L, "message");
        decode(L, &p);
        free(h->data);
        h->data = NULL;
        h->header = h->received = 0;
        return 2;
    }

    int count;
    take(&p, &count, sizeof(count));
    lua_pushstring(L, "result");
    lua_pushboolean(L, kind == FRAME_OK);
    luaL_checkstack(L, count, "truethread result");
    for(int i = 0; i < count; i++) decode(L, &p);
    handle_close(h);
    return count + 2;
}
