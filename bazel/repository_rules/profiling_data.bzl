# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_b9922c3830f3fc284c0394daec3ad3aaabca866f_aarch64_clang_thinlto_pgo_9.1.0-patch-6b1771f8ab49ef0007122d5a.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "462ebbbecf7dee71ee32d03636a8754b1276e25f4b2698db12c58532fd216c57"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_b9922c3830f3fc284c0394daec3ad3aaabca866f_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1771f8ab49ef0007122d5a.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "73612a291c80d5208c3e759926df27040ad61b67ca1e3f4d6b5f102169dfe4be"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_b9922c3830f3fc284c0394daec3ad3aaabca866f_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b17744abad86a0007e354bd.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "0208a127c96c1ca599093112c5ac15aaa488be8de7ab4c7ea8b6352c8901b767"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
