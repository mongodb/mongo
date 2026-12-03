# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_e4fea3e0bfa43bfbe700dd709aeea060177375e6_aarch64_clang_thinlto_pgo_9.1.0-patch-6b10e0669ca2b8000794fb9d.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "6a9e1bf746a34f0e86079c5c341cb7b3974a506e78dcee1adf095daeaa6cf9c9"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_e4fea3e0bfa43bfbe700dd709aeea060177375e6_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b10e0669ca2b8000794fb9d.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "e628242f16995b7d0c8913bce64df7e5b3344b231de93be2a5dfb7d97f606a40"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_e4fea3e0bfa43bfbe700dd709aeea060177375e6_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b10db633001c2000715c719.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "a041174eccbb169e473f8f8b162647bd19537accc244ae8dd12a201471d04606"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
