#define _GNU_SOURCE
#include "lua.h"
#include "lualib.h"
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/time.h>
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

// Results travel from the child to the parent through a pipe:
// size_t payload length, then ok byte, int value count, values.
// A value is its type byte plus data. A table is key/value pairs ended by a nil key.
#define MAX_DEPTH 100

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
            if(parents[i] == self) return "cannot return a cyclic table from truethread";
        if(depth == MAX_DEPTH) return "table returned from truethread is nested too deeply";
        parents[depth] = self;

        if(!lua_checkstack(L, 3)) return "stack overflow while returning from truethread";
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
        return "cannot return a function from truethread";
    case LUA_TTHREAD:
        return "cannot return a coroutine from truethread";
    default:
        return "cannot return userdata or other native values from truethread";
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

typedef struct {
    int fd;
    size_t length;   // payload length, valid once header == sizeof(length)
    size_t header;   // received header bytes
    size_t received; // received payload bytes
    char *data;
} Handle;

static void handle_close(lua_State *L, void *ptr) {
    Handle *h = ptr;
    if(h->fd >= 0) close(h->fd);
    free(h->data);
    h->fd = -1;
    h->data = NULL;
}

// Write end of the pipe in a child, -1 in the main process
static int result_fd = -1;

static void send_result(const Writer *w) {
    // The parent may have dropped the future: get EPIPE instead of dying
    signal(SIGPIPE, SIG_IGN);

    const char *parts[] = { (const char *)&w->size, w->data };
    size_t sizes[] = { sizeof(w->size), w->size };
    for(int i = 0; i < 2; i++) {
        while(sizes[i] > 0) {
            ssize_t n = write(result_fd, parts[i], sizes[i]);
            if(n < 0 && errno == EINTR) continue;
            if(n < 0) return;
            parts[i] += n;
            sizes[i] -= n;
        }
    }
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

    Handle *h = lua_newuserdatadtor(L, sizeof(Handle), handle_close);
    *h = (Handle){ .fd = -1 };
    lua_insert(L, 1);

    int fds[2];
    int failed = pipe2(fds, O_CLOEXEC);
    if(failed && (errno == EMFILE || errno == ENFILE)) {
        // Unused futures keep their pipes open until they are collected
        lua_gc(L, LUA_GCCOLLECT, 0);
        failed = pipe2(fds, O_CLOEXEC);
    }
    if(failed) luaL_error(L, "Failed to create truethread pipe: %s", strerror(errno));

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
    // A nested truethread must not keep the pipe of its parent open
    if(result_fd >= 0) close(result_fd);
    result_fd = fds[1];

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

    Writer w = {0};
    const void *parents[MAX_DEPTH];
    const char *err = NULL;
    int first = lua_gettop(NL) - count + 1;
    put(&w, &ok, 1);
    put(&w, &count, sizeof(count));
    for(int i = 0; i < count && !err; i++)
        err = encode(NL, first + i, &w, parents, 0);

    if(err) {
        ok = 0;
        count = 1;
        w.size = 0;
        put(&w, &ok, 1);
        put(&w, &count, sizeof(count));
        lua_settop(NL, 0);
        lua_pushstring(NL, err);
        encode(NL, -1, &w, parents, 0);
    }
    send_result(&w);
    exit(0);
}

// __read(handle) -> false while the child is running, then true, ok, ...
int vlm___read(lua_State *L) {
    Handle *h = lua_touserdata(L, 1);
    if(!h) luaL_typeerror(L, 1, "truethread handle");

    while(h->fd >= 0) {
        int in_header = h->header < sizeof(h->length);
        char *to = in_header ? (char *)&h->length + h->header : h->data + h->received;
        size_t left = in_header ? sizeof(h->length) - h->header : h->length - h->received;

        ssize_t n = read(h->fd, to, left);
        if(n < 0 && errno == EINTR) continue;
        if(n < 0 && errno == EAGAIN) {
            lua_pushboolean(L, 0);
            return 1;
        }
        if(n <= 0) break;

        if(!in_header) {
            h->received += n;
            if(h->received == h->length) {
                const char *p = h->data;
                int count;
                lua_pushboolean(L, 1);
                lua_pushboolean(L, *p++);
                take(&p, &count, sizeof(count));
                luaL_checkstack(L, count, "truethread result");
                for(int i = 0; i < count; i++) decode(L, &p);
                handle_close(L, h);
                return count + 2;
            }
        } else if((h->header += n) == sizeof(h->length)) {
            h->data = malloc(h->length);
            if(!h->data) break;
        }
    }

    handle_close(L, h);
    lua_pushboolean(L, 1);
    lua_pushboolean(L, 0);
    lua_pushstring(L, "truethread ended without a result");
    return 3;
}
