/*
 * txiki.js - Autoload handler
 *
 * Convention: Class_Name -> classes/Class/Name.js
 * Philosophy: Convention over Configuration
 *
 * Copyright (c) 2024 - Based on PHP autoload principles
 */

#ifndef TJS_AUTOLOAD_H
#define TJS_AUTOLOAD_H

#include <quickjs.h>

/* Initialize autoload handler for the runtime */
void tjs_autoload_init(JSRuntime *rt, void *opaque);

/* Set the project root directory (auto-detected from main script if not set) */
void tjs_autoload_set_root(const char *path);

/* Add a path to search for autoloaded files (relative to project root) */
void tjs_autoload_add_path(const char *path);

/* Clear all autoload paths (will reload from autoload.json on next access) */
void tjs_autoload_clear_paths(void);

/* Set debug mode (prints loaded files) */
void tjs_autoload_set_debug(int enabled);

#endif /* TJS_AUTOLOAD_H */
