/*
 * mozalloc shim - provides moz_xmalloc/moz_xcalloc/etc that libxul.so
 * references as weak undefined symbols.
 *
 * In a normal Firefox build, these are provided by libmozglue.so.
 * In our static-mozglue build, the linker skips the object file because
 * the symbols are weak, leaving them NULL → SIGSEGV on first call.
 *
 * This shim is dlopen'd with RTLD_GLOBAL before libxul.so, providing
 * the strong definitions that resolve the weak references.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

__attribute__((visibility("default")))
void* moz_xmalloc(size_t size) {
    void* ptr = malloc(size);
    if (!ptr) {
        abort();
    }
    return ptr;
}

__attribute__((visibility("default")))
void* moz_xcalloc(size_t count, size_t size) {
    void* ptr = calloc(count, size);
    if (!ptr) {
        abort();
    }
    return ptr;
}

__attribute__((visibility("default")))
void* moz_xrealloc(void* ptr, size_t size) {
    void* new_ptr = realloc(ptr, size);
    if (!new_ptr) {
        abort();
    }
    return new_ptr;
}

__attribute__((visibility("default")))
char* moz_xstrdup(const char* str) {
    char* s = strdup(str);
    if (!s) {
        abort();
    }
    return s;
}

__attribute__((visibility("default")))
void* moz_xmemdup(const void* ptr, size_t size) {
    void* new_ptr = malloc(size);
    if (!new_ptr) {
        abort();
    }
    memcpy(new_ptr, ptr, size);
    return new_ptr;
}

__attribute__((visibility("default")))
void mozalloc_abort(size_t size) {
    (void)size;
    abort();
}

/* C++ mangled name for mozalloc_handle_oom(unsigned long) */
__attribute__((visibility("default")))
void _Z19mozalloc_handle_oomm(size_t size) {
    (void)size;
    abort();
}
