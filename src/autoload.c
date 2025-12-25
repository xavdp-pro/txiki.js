/*
 * txiki.js - Autoload handler
 *
 * Convention: Class_Name -> classes/Class/Name.js
 * Philosophy: Convention over Configuration
 *
 * Copyright (c) 2024 - Based on PHP autoload principles
 */

#include "autoload.h"
#include "private.h"
#include "tjs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libgen.h>

#define MAX_AUTOLOAD_PATHS 16
#define MAX_PATH_LEN 1024

static char *autoload_paths[MAX_AUTOLOAD_PATHS] = { NULL };
static int autoload_paths_count = 0;
static int autoload_debug = 0;
static char project_root[MAX_PATH_LEN] = { 0 };
static int autoload_initialized = 0;

/* Convert class name to file path: Class_Name -> Class/Name */
static char *name_to_path(const char *name) {
    size_t len = strlen(name);
    char *path = malloc(len + 1);
    if (!path) return NULL;
    
    for (size_t i = 0; i < len; i++) {
        path[i] = (name[i] == '_') ? '/' : name[i];
    }
    path[len] = '\0';
    return path;
}

/* Try to load autoload.json from project root */
static void load_autoload_config(JSContext *ctx) {
    if (project_root[0] == '\0') return;
    
    char config_path[MAX_PATH_LEN];
    snprintf(config_path, sizeof(config_path), "%s/autoload.json", project_root);
    
    DynBuf dbuf;
    tjs_dbuf_init(ctx, &dbuf);
    int r = tjs__load_file(ctx, &dbuf, config_path);
    
    if (r == 0) {
        /* Parse JSON config */
        dbuf_putc(&dbuf, '\0');
        
        if (autoload_debug) {
            fprintf(stderr, "[autoload] Loading config: %s\n", config_path);
        }
        
        /* Simple JSON parsing for paths array */
        /* Format: { "paths": ["./classes", "./lib"] } */
        char *json = (char *)dbuf.buf;
        char *paths_start = strstr(json, "\"paths\"");
        if (paths_start) {
            char *arr_start = strchr(paths_start, '[');
            char *arr_end = strchr(paths_start, ']');
            if (arr_start && arr_end) {
                char *p = arr_start + 1;
                while (p < arr_end && autoload_paths_count < MAX_AUTOLOAD_PATHS - 1) {
                    /* Find quoted string */
                    char *quote1 = strchr(p, '"');
                    if (!quote1 || quote1 >= arr_end) break;
                    char *quote2 = strchr(quote1 + 1, '"');
                    if (!quote2 || quote2 >= arr_end) break;
                    
                    /* Extract path */
                    size_t len = quote2 - quote1 - 1;
                    char *path = malloc(MAX_PATH_LEN);
                    if (path) {
                        /* Make path absolute relative to project root */
                        if (quote1[1] == '.' && quote1[2] == '/') {
                            snprintf(path, MAX_PATH_LEN, "%s/%.*s", project_root, (int)(len - 2), quote1 + 3);
                        } else if (quote1[1] == '/') {
                            snprintf(path, MAX_PATH_LEN, "%.*s", (int)len, quote1 + 1);
                        } else {
                            snprintf(path, MAX_PATH_LEN, "%s/%.*s", project_root, (int)len, quote1 + 1);
                        }
                        autoload_paths[autoload_paths_count++] = path;
                        
                        if (autoload_debug) {
                            fprintf(stderr, "[autoload] Added path: %s\n", path);
                        }
                    }
                    p = quote2 + 1;
                }
                autoload_paths[autoload_paths_count] = NULL;
            }
        }
    }
    
    dbuf_free(&dbuf);
    
    /* If no config or no paths, use default */
    if (autoload_paths_count == 0) {
        char *default_path = malloc(MAX_PATH_LEN);
        if (default_path) {
            snprintf(default_path, MAX_PATH_LEN, "%s/classes", project_root);
            autoload_paths[0] = default_path;
            autoload_paths_count = 1;
            autoload_paths[1] = NULL;
            
            if (autoload_debug) {
                fprintf(stderr, "[autoload] Using default path: %s\n", default_path);
            }
        }
    }
}

/* Initialize autoload with project root detection */
static void ensure_initialized(JSContext *ctx) {
    if (autoload_initialized) return;
    autoload_initialized = 1;
    
    /* Get project root from main script path */
    if (project_root[0] == '\0') {
        /* Try to get from current working directory as fallback */
        char cwd[MAX_PATH_LEN];
        if (getcwd(cwd, sizeof(cwd))) {
            strncpy(project_root, cwd, MAX_PATH_LEN - 1);
        }
    }
    
    /* Load config if exists */
    load_autoload_config(ctx);
}

/* Autoload handler called by QuickJS when a variable is not defined */
static JSValue tjs_autoload_handler(JSContext *ctx, const char *name, void *opaque) {
    (void)opaque;
    char full_path[MAX_PATH_LEN];
    char *name_path = NULL;
    JSValue result = JS_UNDEFINED;
    
    /* Ensure initialized */
    ensure_initialized(ctx);
    
    /* Convert name to path (e.g., c_Zest -> c/Zest) */
    name_path = name_to_path(name);
    if (!name_path) {
        return JS_UNDEFINED;
    }
    
    /* Search in configured paths */
    for (int i = 0; i < autoload_paths_count && autoload_paths[i] != NULL; i++) {
        snprintf(full_path, sizeof(full_path), "%s/%s.js", autoload_paths[i], name_path);
        
        DynBuf dbuf;
        tjs_dbuf_init(ctx, &dbuf);
        int r = tjs__load_file(ctx, &dbuf, full_path);
        
        if (r == 0) {
            /* File found - evaluate it */
            if (autoload_debug) {
                fprintf(stderr, "[autoload] Loading: %s\n", full_path);
            }
            
            /* Add null terminator */
            dbuf_putc(&dbuf, '\0');
            
            /* Evaluate the file in global scope */
            JSValue ret = JS_Eval(ctx, (char *)dbuf.buf, dbuf.size - 1, 
                                  full_path, JS_EVAL_TYPE_GLOBAL);
            dbuf_free(&dbuf);
            
            if (JS_IsException(ret)) {
                /* Error in loaded file - propagate immediately */
                free(name_path);
                return ret;
            }
            
            JS_FreeValue(ctx, ret);
            
            /* Get the now-defined variable from global scope */
            JSValue global = JS_GetGlobalObject(ctx);
            result = JS_GetPropertyStr(ctx, global, name);
            JS_FreeValue(ctx, global);
            
            free(name_path);
            return result;
        }
        
        dbuf_free(&dbuf);
    }
    
    /* Not found in any path */
    if (autoload_debug) {
        fprintf(stderr, "[autoload] Not found: %s (tried %s.js in %d paths)\n", 
                name, name_path, autoload_paths_count);
    }
    
    free(name_path);
    return JS_UNDEFINED;
}

void tjs_autoload_init(JSRuntime *rt, void *opaque) {
    JS_SetAutoloadHandler(rt, tjs_autoload_handler, opaque);
}

void tjs_autoload_set_root(const char *path) {
    if (path) {
        /* If path is a file, get its directory */
        char *path_copy = strdup(path);
        if (path_copy) {
            /* Check if it's a file by looking for .js extension */
            size_t len = strlen(path_copy);
            if (len > 3 && strcmp(path_copy + len - 3, ".js") == 0) {
                /* It's a file, get directory */
                char *dir = dirname(path_copy);
                strncpy(project_root, dir, MAX_PATH_LEN - 1);
            } else {
                strncpy(project_root, path_copy, MAX_PATH_LEN - 1);
            }
            free(path_copy);
        }
        
        /* Reset initialization to reload config */
        autoload_initialized = 0;
        
        /* Clear existing paths */
        for (int i = 0; i < autoload_paths_count; i++) {
            free(autoload_paths[i]);
            autoload_paths[i] = NULL;
        }
        autoload_paths_count = 0;
        
        if (autoload_debug) {
            fprintf(stderr, "[autoload] Project root set to: %s\n", project_root);
        }
    }
}

void tjs_autoload_add_path(const char *path) {
    if (autoload_paths_count >= MAX_AUTOLOAD_PATHS - 1) {
        fprintf(stderr, "[autoload] Warning: max paths reached (%d)\n", MAX_AUTOLOAD_PATHS);
        return;
    }
    
    char *full_path = malloc(MAX_PATH_LEN);
    if (!full_path) return;
    
    /* Make path absolute relative to project root if needed */
    if (path[0] == '.' && path[1] == '/') {
        if (project_root[0]) {
            snprintf(full_path, MAX_PATH_LEN, "%s/%s", project_root, path + 2);
        } else {
            strncpy(full_path, path, MAX_PATH_LEN - 1);
        }
    } else if (path[0] != '/') {
        if (project_root[0]) {
            snprintf(full_path, MAX_PATH_LEN, "%s/%s", project_root, path);
        } else {
            strncpy(full_path, path, MAX_PATH_LEN - 1);
        }
    } else {
        strncpy(full_path, path, MAX_PATH_LEN - 1);
    }
    
    autoload_paths[autoload_paths_count++] = full_path;
    autoload_paths[autoload_paths_count] = NULL;
    
    if (autoload_debug) {
        fprintf(stderr, "[autoload] Added path: %s\n", full_path);
    }
}

void tjs_autoload_clear_paths(void) {
    for (int i = 0; i < autoload_paths_count; i++) {
        free(autoload_paths[i]);
        autoload_paths[i] = NULL;
    }
    autoload_paths_count = 0;
    autoload_initialized = 0;  /* Will reload config on next access */
}

void tjs_autoload_set_debug(int enabled) {
    autoload_debug = enabled;
}
