# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_9b81b6e9d4ac1b81da2cf3e8dabd23c47803370a_aarch64_clang_thinlto_pgo_9.1.0-patch-6b2200cedc1f29000767f1bb.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "7e4015ba23e87b99ad8fdea358113d66d2121d4d6ea214f0769cfd39e510f333"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_9b81b6e9d4ac1b81da2cf3e8dabd23c47803370a_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b2200cedc1f29000767f1bb.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "87bc0f104d0abc98bd2a0162e43ac3676a9f1b3be0127157a5d9d7fe8b1d1c1d"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_9b81b6e9d4ac1b81da2cf3e8dabd23c47803370a_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b21ff357c9dae0007d32a77.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "13ce44a5bdb63052d7a61485f3b843c64e454e27c41de68819c357587e555831"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
