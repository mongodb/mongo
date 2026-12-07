# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_9f26224c93b47031d75c491bd5f27f572abb2911_aarch64_clang_thinlto_pgo_9.1.0-patch-6b1380015a02ff0007c1981a.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "fb8fee58f7d9c11bcd41715b029300561c34e9ab3a28ec47d651c8627f59c9a2"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_9f26224c93b47031d75c491bd5f27f572abb2911_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1380015a02ff0007c1981a.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "3eea486c4efa83bb60aee831361e354ae5e6ff04d58b9f842bb786f1025aec4c"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_9f26224c93b47031d75c491bd5f27f572abb2911_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b137f89687a390007ac7cdf.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "e78f81889a290ef215d4bfbf5352062c4ae7e707c1a436ad759026b49f5885c0"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
