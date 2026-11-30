# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_2783a94e397d92e1aaf7d0e803e510d3582fea41_aarch64_clang_thinlto_pgo_9.1.0-patch-6b0a55abe5eaeb000708a211.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "5be6e0d1a0a9c69ccfaa6da9bef2350193157616149da5572d5d770c4579b465"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_2783a94e397d92e1aaf7d0e803e510d3582fea41_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0a55abe5eaeb000708a211.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "8847ed2a34fc2fe1ed3b9739284dd8420c93d2671bbe54a3df121f28a481b1ba"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_2783a94e397d92e1aaf7d0e803e510d3582fea41_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0a4439381b09000798751c.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "3aae69c309a96f4ad9579117a38595d606039620d813b91a9f84db4be03abfb3"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
