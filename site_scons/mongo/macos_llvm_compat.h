/* Newer macOS SDK availability headers use a generic deployment-version macro.
 * Clang 12 provides the equivalent macOS-specific macro instead. Preserve the
 * compiler's actual target version, including command-line overrides.
 */
#if defined(__APPLE__) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && \
    !defined(__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__)
#define __ENVIRONMENT_OS_VERSION_MIN_REQUIRED__ __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__
#endif
