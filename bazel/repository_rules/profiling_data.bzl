# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_a07383777eab5f88b3815ccf66e652e581ec597d_aarch64_clang_thinlto_pgo_9.1.0-patch-6b0e3a01d772cc00087cd830.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "0715293226f944a12c3457ef86a5883c24357eda35c2b446ee77a3a12249e68b"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_a07383777eab5f88b3815ccf66e652e581ec597d_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0e3a01d772cc00087cd830.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "42cbd9fd159fb7008e76526a47427eae222f8dc499e312ee895586130ae6bcbc"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_a07383777eab5f88b3815ccf66e652e581ec597d_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0e383e623ea90007187f24.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "dc1a3bfd91ab42c76d8d440b6e45766af6001a67b24282b028362f58201ea6e3"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
