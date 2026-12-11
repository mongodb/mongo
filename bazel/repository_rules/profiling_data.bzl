# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_a1d2630b9a42822f2f63247bf01663ec989af377_aarch64_clang_thinlto_pgo_9.1.0-patch-6b1b678c48c51200076fbb05.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "c05e30d3cf4a10d8fdfc90acd84c97a08b21c90051d91f13304b995e186b26d0"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_a1d2630b9a42822f2f63247bf01663ec989af377_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1b678c48c51200076fbb05.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "086430625dbdce28980bdb1da809351a13e03f1f55e70eaaf986bdc2827eb0cf"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_a1d2630b9a42822f2f63247bf01663ec989af377_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1b6883d81ffa000754a7bd.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "e9776a058880ed874200dc47650cf4f6863f275c3297f63d6e9a26a589c663b9"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
