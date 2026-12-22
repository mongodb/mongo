# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_c16548b083072e15d6147c4e381c8b3c794b187a_aarch64_clang_thinlto_pgo_9.1.0-patch-6b29e93aecce350007233ec6.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "0a7ccca0dcf572005feed30d55f8eaa3073a15481a8b282d5a6f68f2f757bd7e"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_c16548b083072e15d6147c4e381c8b3c794b187a_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b29e93aecce350007233ec6.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "1a5abc0a64d4e3c96e7cc785620e01b823317ec84b226b9947b490dae38ec100"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_c16548b083072e15d6147c4e381c8b3c794b187a_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b29e90447e560000720e6b3.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "2f67a205f9b31185d7edc3be2478279d36d7013df88f9607a025fca3b0957156"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
