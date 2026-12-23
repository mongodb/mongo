# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_aa4133159ae6f7f9f6ad0ca16624344fa423e1df_aarch64_clang_thinlto_pgo_9.1.0-patch-6b2b3aa15ce4e4000704134e.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "7072372b05c5972484efd83ac1a0be5ef53b2e70494cb8f4feae5e8106bc171e"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_aa4133159ae6f7f9f6ad0ca16624344fa423e1df_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b2b3aa15ce4e4000704134e.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "756cbe60fab47eac7ff33012a70457636fc7b682f836c79fe43e6300f0d992b5"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_aa4133159ae6f7f9f6ad0ca16624344fa423e1df_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b2b3aa0e445d70007713a1e.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "bb0f52030981bb2dbb3ede03994508956f0e11c97761c0a7b89cf72bbd9e2e04"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
