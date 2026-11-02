# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_43803d063ec4dddde777c425133fcf42bde42210_aarch64_clang_thinlto_pgo_9.0.6-patch-6ae2bcbf30be9600073fda96.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "e03d57e664e146be3de629896e16c1adafa85d72aecfb77be72bd7e2ab7ac75c"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_43803d063ec4dddde777c425133fcf42bde42210_aarch64_clang_thinlto_pgo_bolt_9.0.6-patch-6ae2bcbf30be9600073fda96.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "42599f708f4f431b2756d0ba2315dbb27a3daff2cfea29113653388182d1d3a1"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_43803d063ec4dddde777c425133fcf42bde42210_x86_64_clang_thinlto_pgo_bolt_9.0.6-patch-6ae2be16fbc6470007c507c8.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "ef76a8d2aac0039c25251420b31a04b8cc1b1502e58f0d9e75f1f9474c40f457"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
