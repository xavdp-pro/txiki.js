/*
 * MySQL Native Module for txiki.js
 * Avec protocole binaire (prepared statements) et connection pooling
 */

#include "private.h"
#include "utils.h"

#ifdef TJS_HAVE_MYSQL

#include <mysql/mysql.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

/* Connection Pool */
#define MAX_POOL_SIZE 20

typedef struct {
    MYSQL *conn;
    int in_use;
    time_t last_used;
} PooledConnection;

typedef struct {
    PooledConnection connections[MAX_POOL_SIZE];
    int size;
    int max_size;
    char host[256];
    char user[256];
    char pass[256];
    char db[256];
    int port;
    pthread_mutex_t mutex;
} ConnectionPool;

static ConnectionPool *global_pool = NULL;

/* Pool functions */
static ConnectionPool* pool_create(const char *host, const char *user, const char *pass, const char *db, int port, int max_size) {
    ConnectionPool *pool = calloc(1, sizeof(ConnectionPool));
    if (!pool) return NULL;
    
    strncpy(pool->host, host, sizeof(pool->host) - 1);
    strncpy(pool->user, user, sizeof(pool->user) - 1);
    strncpy(pool->pass, pass, sizeof(pool->pass) - 1);
    strncpy(pool->db, db, sizeof(pool->db) - 1);
    pool->port = port;
    pool->max_size = max_size > MAX_POOL_SIZE ? MAX_POOL_SIZE : max_size;
    pool->size = 0;
    pthread_mutex_init(&pool->mutex, NULL);
    
    return pool;
}

static MYSQL* pool_get_connection(ConnectionPool *pool) {
    if (!pool) return NULL;
    
    pthread_mutex_lock(&pool->mutex);
    
    // Find available connection
    for (int i = 0; i < pool->size; i++) {
        if (!pool->connections[i].in_use && pool->connections[i].conn) {
            // Check if connection is still alive
            if (mysql_ping(pool->connections[i].conn) == 0) {
                pool->connections[i].in_use = 1;
                pool->connections[i].last_used = time(NULL);
                pthread_mutex_unlock(&pool->mutex);
                return pool->connections[i].conn;
            } else {
                // Connection dead, close it
                mysql_close(pool->connections[i].conn);
                pool->connections[i].conn = NULL;
            }
        }
    }
    
    // Create new connection if pool not full
    if (pool->size < pool->max_size) {
        MYSQL *conn = mysql_init(NULL);
        if (conn) {
            // Set charset (MYSQL_OPT_RECONNECT is deprecated in MySQL 8.0+)
            mysql_options(conn, MYSQL_SET_CHARSET_NAME, "utf8mb4");
            
            if (mysql_real_connect(conn, pool->host, pool->user, pool->pass, pool->db, pool->port, NULL, CLIENT_MULTI_STATEMENTS)) {
                int idx = pool->size++;
                pool->connections[idx].conn = conn;
                pool->connections[idx].in_use = 1;
                pool->connections[idx].last_used = time(NULL);
                pthread_mutex_unlock(&pool->mutex);
                return conn;
            }
            mysql_close(conn);
        }
    }
    
    pthread_mutex_unlock(&pool->mutex);
    return NULL;
}

static void pool_release_connection(ConnectionPool *pool, MYSQL *conn) {
    if (!pool || !conn) return;
    
    pthread_mutex_lock(&pool->mutex);
    for (int i = 0; i < pool->size; i++) {
        if (pool->connections[i].conn == conn) {
            pool->connections[i].in_use = 0;
            break;
        }
    }
    pthread_mutex_unlock(&pool->mutex);
}

static void pool_destroy(ConnectionPool *pool) {
    if (!pool) return;
    
    pthread_mutex_lock(&pool->mutex);
    for (int i = 0; i < pool->size; i++) {
        if (pool->connections[i].conn) {
            mysql_close(pool->connections[i].conn);
        }
    }
    pthread_mutex_unlock(&pool->mutex);
    pthread_mutex_destroy(&pool->mutex);
    free(pool);
}

/* MySQL Connection Class */
typedef struct {
    MYSQL *conn;
    MYSQL_RES *result;
    int connected;
    int from_pool;
    ConnectionPool *pool;
} TJSMysql;

static JSClassID tjs_mysql_class_id;

static void tjs_mysql_finalizer(JSRuntime *rt, JSValue val) {
    TJSMysql *m = JS_GetOpaque(val, tjs_mysql_class_id);
    if (m) {
        if (m->result) mysql_free_result(m->result);
        if (m->conn) {
            if (m->from_pool && m->pool) {
                pool_release_connection(m->pool, m->conn);
            } else {
                mysql_close(m->conn);
            }
        }
        js_free_rt(rt, m);
    }
}

static JSClassDef tjs_mysql_class = { "MySQL", .finalizer = tjs_mysql_finalizer };

/* Prepared Statement Class - Binary Protocol */
typedef struct {
    MYSQL_STMT *stmt;
    MYSQL_BIND *params;
    MYSQL_BIND *results;
    MYSQL_RES *meta;
    unsigned long *param_lengths;
    unsigned long *result_lengths;
    bool *param_nulls;
    bool *result_nulls;
    char **param_buffers;
    char **result_buffers;
    int param_count;
    int field_count;
    TJSMysql *mysql;
} TJSMysqlStmt;

static JSClassID tjs_mysql_stmt_class_id;

static void tjs_mysql_stmt_finalizer(JSRuntime *rt, JSValue val) {
    TJSMysqlStmt *s = JS_GetOpaque(val, tjs_mysql_stmt_class_id);
    if (s) {
        if (s->stmt) mysql_stmt_close(s->stmt);
        if (s->params) js_free_rt(rt, s->params);
        if (s->results) js_free_rt(rt, s->results);
        if (s->param_lengths) js_free_rt(rt, s->param_lengths);
        if (s->result_lengths) js_free_rt(rt, s->result_lengths);
        if (s->param_nulls) js_free_rt(rt, s->param_nulls);
        if (s->result_nulls) js_free_rt(rt, s->result_nulls);
        if (s->param_buffers) {
            for (int i = 0; i < s->param_count; i++) {
                if (s->param_buffers[i]) js_free_rt(rt, s->param_buffers[i]);
            }
            js_free_rt(rt, s->param_buffers);
        }
        if (s->result_buffers) {
            for (int i = 0; i < s->field_count; i++) {
                if (s->result_buffers[i]) js_free_rt(rt, s->result_buffers[i]);
            }
            js_free_rt(rt, s->result_buffers);
        }
        if (s->meta) mysql_free_result(s->meta);
        js_free_rt(rt, s);
    }
}

static JSClassDef tjs_mysql_stmt_class = { "MySQLStatement", .finalizer = tjs_mysql_stmt_finalizer };

/* Constructor */
static JSValue tjs_mysql_constructor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    TJSMysql *m = js_mallocz(ctx, sizeof(*m));
    if (!m) return JS_EXCEPTION;
    
    m->conn = mysql_init(NULL);
    if (!m->conn) {
        js_free(ctx, m);
        return JS_ThrowInternalError(ctx, "mysql_init failed");
    }
    
    m->result = NULL;
    m->connected = 0;
    m->from_pool = 0;
    m->pool = NULL;
    
    JSValue obj = JS_NewObjectClass(ctx, tjs_mysql_class_id);
    if (JS_IsException(obj)) {
        mysql_close(m->conn);
        js_free(ctx, m);
        return obj;
    }
    
    JS_SetOpaque(obj, m);
    return obj;
}

/* connect(host, user, password, database, port) */
static JSValue tjs_mysql_connect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (!m) return JS_EXCEPTION;
    
    const char *host = JS_ToCString(ctx, argv[0]);
    const char *user = JS_ToCString(ctx, argv[1]);
    const char *pass = JS_ToCString(ctx, argv[2]);
    const char *db = JS_ToCString(ctx, argv[3]);
    int port = 3306;
    if (argc > 4) JS_ToInt32(ctx, &port, argv[4]);
    
    mysql_options(m->conn, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    
    // Enable CLIENT_MULTI_STATEMENTS for better performance
    MYSQL *result = mysql_real_connect(m->conn, host, user, pass, db, port, NULL, CLIENT_MULTI_STATEMENTS);
    
    JS_FreeCString(ctx, host);
    JS_FreeCString(ctx, user);
    JS_FreeCString(ctx, pass);
    JS_FreeCString(ctx, db);
    
    if (!result) return JS_FALSE;
    m->connected = 1;
    return JS_TRUE;
}

/* query(sql) - returns array of objects */
static JSValue tjs_mysql_query(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (!m || !m->connected) return JS_ThrowInternalError(ctx, "Not connected");
    
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_EXCEPTION;
    
    if (m->result) { mysql_free_result(m->result); m->result = NULL; }
    
    int ret = mysql_real_query(m->conn, sql, strlen(sql));
    JS_FreeCString(ctx, sql);
    
    if (ret != 0) return JS_ThrowInternalError(ctx, "Query failed: %s", mysql_error(m->conn));
    
    m->result = mysql_store_result(m->conn);
    if (!m->result) return JS_NewArray(ctx);
    
    JSValue arr = JS_NewArray(ctx);
    unsigned int num_fields = mysql_num_fields(m->result);
    MYSQL_FIELD *fields = mysql_fetch_fields(m->result);
    MYSQL_ROW row;
    uint32_t row_idx = 0;
    
    while ((row = mysql_fetch_row(m->result))) {
        unsigned long *lengths = mysql_fetch_lengths(m->result);
        JSValue obj = JS_NewObject(ctx);
        
        for (unsigned int i = 0; i < num_fields; i++) {
            JSValue val;
            if (row[i] == NULL) {
                val = JS_NULL;
            } else {
                switch (fields[i].type) {
                    case MYSQL_TYPE_TINY: case MYSQL_TYPE_SHORT: case MYSQL_TYPE_LONG: case MYSQL_TYPE_INT24:
                        val = JS_NewInt32(ctx, atoi(row[i])); break;
                    case MYSQL_TYPE_LONGLONG:
                        val = JS_NewInt64(ctx, atoll(row[i])); break;
                    case MYSQL_TYPE_FLOAT: case MYSQL_TYPE_DOUBLE: case MYSQL_TYPE_DECIMAL: case MYSQL_TYPE_NEWDECIMAL:
                        val = JS_NewFloat64(ctx, atof(row[i])); break;
                    default:
                        val = JS_NewStringLen(ctx, row[i], lengths[i]); break;
                }
            }
            JS_SetPropertyStr(ctx, obj, fields[i].name, val);
        }
        JS_SetPropertyUint32(ctx, arr, row_idx++, obj);
    }
    return arr;
}

/* exec(sql) - returns affected rows */
static JSValue tjs_mysql_exec(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (!m || !m->connected) return JS_ThrowInternalError(ctx, "Not connected");
    
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_EXCEPTION;
    
    int ret = mysql_real_query(m->conn, sql, strlen(sql));
    JS_FreeCString(ctx, sql);
    
    if (ret != 0) return JS_ThrowInternalError(ctx, "Exec failed: %s", mysql_error(m->conn));
    
    MYSQL_RES *res = mysql_store_result(m->conn);
    if (res) mysql_free_result(res);
    
    return JS_NewInt64(ctx, mysql_affected_rows(m->conn));
}

/* prepare(sql) - Binary protocol prepared statement */
static JSValue tjs_mysql_prepare(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (!m || !m->connected) return JS_ThrowInternalError(ctx, "Not connected");
    
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_EXCEPTION;
    
    MYSQL_STMT *stmt = mysql_stmt_init(m->conn);
    if (!stmt) { JS_FreeCString(ctx, sql); return JS_ThrowInternalError(ctx, "mysql_stmt_init failed"); }
    
    if (mysql_stmt_prepare(stmt, sql, strlen(sql)) != 0) {
        const char *err = mysql_stmt_error(stmt);
        mysql_stmt_close(stmt);
        JS_FreeCString(ctx, sql);
        return JS_ThrowInternalError(ctx, "Prepare failed: %s", err);
    }
    JS_FreeCString(ctx, sql);
    
    TJSMysqlStmt *s = js_mallocz(ctx, sizeof(*s));
    if (!s) { mysql_stmt_close(stmt); return JS_EXCEPTION; }
    
    s->stmt = stmt;
    s->mysql = m;
    s->param_count = mysql_stmt_param_count(stmt);
    s->meta = mysql_stmt_result_metadata(stmt);
    s->field_count = s->meta ? mysql_num_fields(s->meta) : 0;
    
    // Allocate param bindings
    if (s->param_count > 0) {
        s->params = js_mallocz(ctx, sizeof(MYSQL_BIND) * s->param_count);
        s->param_lengths = js_mallocz(ctx, sizeof(unsigned long) * s->param_count);
        s->param_nulls = js_mallocz(ctx, sizeof(bool) * s->param_count);
        s->param_buffers = js_mallocz(ctx, sizeof(char*) * s->param_count);
    }
    
    // Allocate result bindings
    if (s->field_count > 0) {
        s->results = js_mallocz(ctx, sizeof(MYSQL_BIND) * s->field_count);
        s->result_lengths = js_mallocz(ctx, sizeof(unsigned long) * s->field_count);
        s->result_nulls = js_mallocz(ctx, sizeof(bool) * s->field_count);
        s->result_buffers = js_mallocz(ctx, sizeof(char*) * s->field_count);
    }
    
    JSValue obj = JS_NewObjectClass(ctx, tjs_mysql_stmt_class_id);
    if (JS_IsException(obj)) { mysql_stmt_close(stmt); js_free(ctx, s); return obj; }
    JS_SetOpaque(obj, s);
    return obj;
}

/* Statement execute(params...) - Binary protocol */
static JSValue tjs_mysql_stmt_execute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysqlStmt *s = JS_GetOpaque2(ctx, this_val, tjs_mysql_stmt_class_id);
    if (!s || !s->stmt) return JS_ThrowInternalError(ctx, "Invalid statement");
    
    // Bind parameters
    for (int i = 0; i < s->param_count && i < argc; i++) {
        JSValue val = argv[i];
        MYSQL_BIND *bind = &s->params[i];
        memset(bind, 0, sizeof(MYSQL_BIND));
        
        if (JS_IsNull(val) || JS_IsUndefined(val)) {
            s->param_nulls[i] = 1;
            bind->is_null = &s->param_nulls[i];
            bind->buffer_type = MYSQL_TYPE_NULL;
        } else if (JS_IsBool(val)) {
            if (s->param_buffers[i]) js_free(ctx, s->param_buffers[i]);
            s->param_buffers[i] = js_malloc(ctx, sizeof(int));
            *(int*)s->param_buffers[i] = JS_ToBool(ctx, val);
            bind->buffer_type = MYSQL_TYPE_LONG;
            bind->buffer = s->param_buffers[i];
        } else if (JS_VALUE_GET_TAG(val) == JS_TAG_INT) {
            if (s->param_buffers[i]) js_free(ctx, s->param_buffers[i]);
            s->param_buffers[i] = js_malloc(ctx, sizeof(int64_t));
            JS_ToInt64(ctx, (int64_t*)s->param_buffers[i], val);
            bind->buffer_type = MYSQL_TYPE_LONGLONG;
            bind->buffer = s->param_buffers[i];
        } else if (JS_VALUE_GET_TAG(val) == JS_TAG_FLOAT64) {
            if (s->param_buffers[i]) js_free(ctx, s->param_buffers[i]);
            s->param_buffers[i] = js_malloc(ctx, sizeof(double));
            JS_ToFloat64(ctx, (double*)s->param_buffers[i], val);
            bind->buffer_type = MYSQL_TYPE_DOUBLE;
            bind->buffer = s->param_buffers[i];
        } else {
            size_t len;
            const char *str = JS_ToCStringLen(ctx, &len, val);
            if (s->param_buffers[i]) js_free(ctx, s->param_buffers[i]);
            s->param_buffers[i] = js_malloc(ctx, len + 1);
            memcpy(s->param_buffers[i], str, len + 1);
            JS_FreeCString(ctx, str);
            bind->buffer_type = MYSQL_TYPE_STRING;
            bind->buffer = s->param_buffers[i];
            bind->buffer_length = len;
            s->param_lengths[i] = len;
            bind->length = &s->param_lengths[i];
        }
    }
    
    if (s->param_count > 0 && mysql_stmt_bind_param(s->stmt, s->params) != 0) {
        return JS_ThrowInternalError(ctx, "Bind param failed: %s", mysql_stmt_error(s->stmt));
    }
    
    if (mysql_stmt_execute(s->stmt) != 0) {
        return JS_ThrowInternalError(ctx, "Execute failed: %s", mysql_stmt_error(s->stmt));
    }
    
    // For SELECT, fetch results
    if (s->field_count > 0) {
        MYSQL_FIELD *fields = mysql_fetch_fields(s->meta);
        
        // Setup result bindings
        for (int i = 0; i < s->field_count; i++) {
            MYSQL_BIND *bind = &s->results[i];
            memset(bind, 0, sizeof(MYSQL_BIND));
            
            size_t buf_size = fields[i].length + 1;
            if (buf_size < 256) buf_size = 256;
            if (s->result_buffers[i]) js_free(ctx, s->result_buffers[i]);
            s->result_buffers[i] = js_mallocz(ctx, buf_size);
            
            bind->buffer_type = MYSQL_TYPE_STRING;
            bind->buffer = s->result_buffers[i];
            bind->buffer_length = buf_size;
            bind->length = &s->result_lengths[i];
            bind->is_null = &s->result_nulls[i];
        }
        
        mysql_stmt_bind_result(s->stmt, s->results);
        mysql_stmt_store_result(s->stmt);
        
        JSValue arr = JS_NewArray(ctx);
        uint32_t row_idx = 0;
        
        while (mysql_stmt_fetch(s->stmt) == 0) {
            JSValue obj = JS_NewObject(ctx);
            for (int i = 0; i < s->field_count; i++) {
                JSValue val;
                if (s->result_nulls[i]) {
                    val = JS_NULL;
                } else {
                    val = JS_NewStringLen(ctx, s->result_buffers[i], s->result_lengths[i]);
                }
                JS_SetPropertyStr(ctx, obj, fields[i].name, val);
            }
            JS_SetPropertyUint32(ctx, arr, row_idx++, obj);
        }
        return arr;
    }
    
    return JS_NewInt64(ctx, mysql_stmt_affected_rows(s->stmt));
}

/* Statement close */
static JSValue tjs_mysql_stmt_close(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysqlStmt *s = JS_GetOpaque2(ctx, this_val, tjs_mysql_stmt_class_id);
    if (s && s->stmt) {
        mysql_stmt_close(s->stmt);
        s->stmt = NULL;
    }
    return JS_UNDEFINED;
}

/* Statement lastInsertId */
static JSValue tjs_mysql_stmt_last_insert_id(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysqlStmt *s = JS_GetOpaque2(ctx, this_val, tjs_mysql_stmt_class_id);
    if (!s || !s->stmt) return JS_NewInt64(ctx, 0);
    return JS_NewInt64(ctx, mysql_stmt_insert_id(s->stmt));
}

/* Other MySQL methods */
static JSValue tjs_mysql_last_insert_id(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    return m && m->connected ? JS_NewInt64(ctx, mysql_insert_id(m->conn)) : JS_NewInt64(ctx, 0);
}

static JSValue tjs_mysql_affected_rows(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    return m && m->connected ? JS_NewInt64(ctx, mysql_affected_rows(m->conn)) : JS_NewInt64(ctx, 0);
}

static JSValue tjs_mysql_escape(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (!m || !m->connected) return JS_EXCEPTION;
    
    size_t len;
    const char *str = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!str) return JS_EXCEPTION;
    
    char *escaped = js_malloc(ctx, len * 2 + 1);
    unsigned long new_len = mysql_real_escape_string(m->conn, escaped, str, len);
    JS_FreeCString(ctx, str);
    
    JSValue result = JS_NewStringLen(ctx, escaped, new_len);
    js_free(ctx, escaped);
    return result;
}

static JSValue tjs_mysql_error(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    return JS_NewString(ctx, m && m->conn ? mysql_error(m->conn) : "Not initialized");
}

static JSValue tjs_mysql_close(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    if (m) {
        if (m->result) { mysql_free_result(m->result); m->result = NULL; }
        if (m->conn) {
            if (m->from_pool && m->pool) pool_release_connection(m->pool, m->conn);
            else mysql_close(m->conn);
            m->conn = NULL;
        }
        m->connected = 0;
    }
    return JS_UNDEFINED;
}

static JSValue tjs_mysql_ping(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    TJSMysql *m = JS_GetOpaque2(ctx, this_val, tjs_mysql_class_id);
    return m && m->conn && mysql_ping(m->conn) == 0 ? JS_TRUE : JS_FALSE;
}

/* Pool functions exposed to JS */
static JSValue tjs_mysql_pool_create(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *host = JS_ToCString(ctx, argv[0]);
    const char *user = JS_ToCString(ctx, argv[1]);
    const char *pass = JS_ToCString(ctx, argv[2]);
    const char *db = JS_ToCString(ctx, argv[3]);
    int port = 3306, max_size = 10;
    if (argc > 4) JS_ToInt32(ctx, &port, argv[4]);
    if (argc > 5) JS_ToInt32(ctx, &max_size, argv[5]);
    
    if (global_pool) pool_destroy(global_pool);
    global_pool = pool_create(host, user, pass, db, port, max_size);
    
    JS_FreeCString(ctx, host);
    JS_FreeCString(ctx, user);
    JS_FreeCString(ctx, pass);
    JS_FreeCString(ctx, db);
    
    return global_pool ? JS_TRUE : JS_FALSE;
}

static JSValue tjs_mysql_pool_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    if (!global_pool) return JS_ThrowInternalError(ctx, "Pool not initialized");
    
    MYSQL *conn = pool_get_connection(global_pool);
    if (!conn) return JS_ThrowInternalError(ctx, "No available connections");
    
    TJSMysql *m = js_mallocz(ctx, sizeof(*m));
    if (!m) { pool_release_connection(global_pool, conn); return JS_EXCEPTION; }
    
    m->conn = conn;
    m->connected = 1;
    m->from_pool = 1;
    m->pool = global_pool;
    
    JSValue obj = JS_NewObjectClass(ctx, tjs_mysql_class_id);
    if (JS_IsException(obj)) { pool_release_connection(global_pool, conn); js_free(ctx, m); return obj; }
    JS_SetOpaque(obj, m);
    return obj;
}

static JSValue tjs_mysql_pool_stats(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    if (!global_pool) return JS_NULL;
    
    JSValue obj = JS_NewObject(ctx);
    int in_use = 0, available = 0;
    
    pthread_mutex_lock(&global_pool->mutex);
    for (int i = 0; i < global_pool->size; i++) {
        if (global_pool->connections[i].in_use) in_use++;
        else available++;
    }
    pthread_mutex_unlock(&global_pool->mutex);
    
    JS_SetPropertyStr(ctx, obj, "size", JS_NewInt32(ctx, global_pool->size));
    JS_SetPropertyStr(ctx, obj, "maxSize", JS_NewInt32(ctx, global_pool->max_size));
    JS_SetPropertyStr(ctx, obj, "inUse", JS_NewInt32(ctx, in_use));
    JS_SetPropertyStr(ctx, obj, "available", JS_NewInt32(ctx, available));
    return obj;
}

/* Function lists */
static const JSCFunctionListEntry tjs_mysql_proto_funcs[] = {
    TJS_CFUNC_DEF("connect", 5, tjs_mysql_connect),
    TJS_CFUNC_DEF("query", 1, tjs_mysql_query),
    TJS_CFUNC_DEF("exec", 1, tjs_mysql_exec),
    TJS_CFUNC_DEF("prepare", 1, tjs_mysql_prepare),
    TJS_CFUNC_DEF("lastInsertId", 0, tjs_mysql_last_insert_id),
    TJS_CFUNC_DEF("affectedRows", 0, tjs_mysql_affected_rows),
    TJS_CFUNC_DEF("escape", 1, tjs_mysql_escape),
    TJS_CFUNC_DEF("error", 0, tjs_mysql_error),
    TJS_CFUNC_DEF("close", 0, tjs_mysql_close),
    TJS_CFUNC_DEF("ping", 0, tjs_mysql_ping),
};

static const JSCFunctionListEntry tjs_mysql_stmt_proto_funcs[] = {
    TJS_CFUNC_DEF("execute", 0, tjs_mysql_stmt_execute),
    TJS_CFUNC_DEF("close", 0, tjs_mysql_stmt_close),
    TJS_CFUNC_DEF("lastInsertId", 0, tjs_mysql_stmt_last_insert_id),
};

static const JSCFunctionListEntry tjs_mysql_pool_funcs[] = {
    TJS_CFUNC_DEF("createPool", 6, tjs_mysql_pool_create),
    TJS_CFUNC_DEF("getConnection", 0, tjs_mysql_pool_get),
    TJS_CFUNC_DEF("poolStats", 0, tjs_mysql_pool_stats),
};

void tjs__mod_mysql_init(JSContext *ctx, JSValue ns) {
    JSRuntime *rt = JS_GetRuntime(ctx);
    
    /* MySQL class */
    JS_NewClassID(rt, &tjs_mysql_class_id);
    JS_NewClass(rt, tjs_mysql_class_id, &tjs_mysql_class);
    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, proto, tjs_mysql_proto_funcs, countof(tjs_mysql_proto_funcs));
    JS_SetClassProto(ctx, tjs_mysql_class_id, proto);
    
    JSValue constructor = JS_NewCFunction2(ctx, tjs_mysql_constructor, "MySQL", 0, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, constructor, proto);
    
    // Add pool functions to constructor
    JS_SetPropertyFunctionList(ctx, constructor, tjs_mysql_pool_funcs, countof(tjs_mysql_pool_funcs));
    
    /* MySQLStatement class */
    JS_NewClassID(rt, &tjs_mysql_stmt_class_id);
    JS_NewClass(rt, tjs_mysql_stmt_class_id, &tjs_mysql_stmt_class);
    JSValue stmt_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, stmt_proto, tjs_mysql_stmt_proto_funcs, countof(tjs_mysql_stmt_proto_funcs));
    JS_SetClassProto(ctx, tjs_mysql_stmt_class_id, stmt_proto);
    
    /* Expose on core and globalThis */
    JS_DefinePropertyValueStr(ctx, ns, "MySQL", JS_DupValue(ctx, constructor), JS_PROP_C_W_E);
    JSValue global = JS_GetGlobalObject(ctx);
    JS_DefinePropertyValueStr(ctx, global, "MySQL", constructor, JS_PROP_C_W_E);
    JS_FreeValue(ctx, global);
}

#else /* !TJS_HAVE_MYSQL */
void tjs__mod_mysql_init(JSContext *ctx, JSValue ns) { }
#endif
