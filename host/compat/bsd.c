/* The two libbsd functions that ESP-IDF's linux target uses. Ubuntu has no
 * 32 bit libbsd to install next to the 64 bit one. */
#include <stddef.h>
#include <string.h>

size_t strlcpy(char *dst, const char *src, size_t size)
{
    size_t len = strlen(src);
    if (size) {
        size_t n = len < size - 1 ? len : size - 1;
        memcpy(dst, src, n);
        dst[n] = 0;
    }
    return len;
}

size_t strlcat(char *dst, const char *src, size_t size)
{
    size_t len = strnlen(dst, size);
    return len == size ? size + strlen(src) : len + strlcpy(dst + len, src, size - len);
}
