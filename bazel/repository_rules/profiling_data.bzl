# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_856a38d90b684045d88ff03de9d18447542015d0_aarch64_clang_thinlto_pgo_9.1.0-patch-6b0f8aab1e808a0007637b83.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "aa423dd24e7313403fae575c1f6ef9503ac18ee5c2c6e4b07ad1b8b881374e32"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_856a38d90b684045d88ff03de9d18447542015d0_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0f8aab1e808a0007637b83.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "ac40cd595749fd6bfcfa7a3dd831b02c692a9fb98dcb87aefd496ed27f0339f3"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_856a38d90b684045d88ff03de9d18447542015d0_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b0f8c8321da370007f1758c.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "3e3a9bdb557f69fc6d5d4591a308545f300d47d19ccd1876bbe2e9c33ed4f1ca"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
