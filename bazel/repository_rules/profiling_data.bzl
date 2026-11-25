# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_6dde09806f031d5b15db7c8f60d2e3809a762bff_aarch64_clang_thinlto_pgo_9.1.0-patch-6b064f122f6b4700074358a7.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "b1864d8366da0515908a8e548364af4a05a0d4e6eb690ada189f9cb2007b9f15"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_6dde09806f031d5b15db7c8f60d2e3809a762bff_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b064f122f6b4700074358a7.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "711b77a2114a9a07be4e04ad298da953c49872e34205f1e36b5765e62cc7b40a"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_6dde09806f031d5b15db7c8f60d2e3809a762bff_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0650d5acb1450007a0d45b.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "53d54709da41a6ae23bc2abc62a88c74899244084e01b59deebc128f5ccb1bf4"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
