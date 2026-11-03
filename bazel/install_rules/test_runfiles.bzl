"""Package test data at its Bazel runfiles paths for native resmoke execution."""

load("@rules_pkg//pkg:providers.bzl", "PackageFilesInfo")

def _test_runfiles_impl(ctx):
    mappings = {}
    empty_paths = []
    for target in ctx.attr.srcs:
        info = target[DefaultInfo]

        # The install already contains the test executables. Shared libraries can
        # also be primary outputs, and must retain their runtime paths here.
        binaries = {
            file.path: True
            for file in info.files.to_list()
            if file.extension not in ["so", "dylib", "dll"]
        }
        runfiles = info.default_runfiles.merge(info.data_runfiles)
        for file in runfiles.files.to_list():
            if file.path.replace("_with_debug", "") in binaries:
                continue
            path = file.short_path
            if path.startswith("../"):
                path = path[3:]
            else:
                path = ctx.workspace_name + "/" + path
            mappings["runfiles/" + path] = file
        for entry in runfiles.symlinks.to_list():
            mappings["runfiles/" + ctx.workspace_name + "/" + entry.path] = entry.target_file
        for entry in runfiles.root_symlinks.to_list():
            mappings["runfiles/" + entry.path] = entry.target_file
        empty_paths.extend(runfiles.empty_filenames.to_list())
    if empty_paths:
        empty = ctx.actions.declare_file(ctx.label.name + "_empty")
        ctx.actions.write(empty, "")
        for path in empty_paths:
            mappings["runfiles/" + path] = empty
    return [
        DefaultInfo(files = depset(mappings.values())),
        # Native tests copy fixtures and mutate the copies. Preserve executable
        # runfiles while making them owner-writable instead of pkg_tar's 0555 default.
        PackageFilesInfo(dest_src_map = mappings, attributes = {"mode": "0755"}),
    ]

test_runfiles = rule(
    implementation = _test_runfiles_impl,
    attrs = {"srcs": attr.label_list()},
)
