# Copyright (c) MongoDB, Inc.
# SPDX-License-Identifier: SSPL-1.0

"""Configs IDL plugin.

Parses the top-level `configs` block and the `configs` key under `global`, binds both, and
generates the option registration and storage functions for them.
"""

import hashlib
from dataclasses import dataclass

import yaml

from ... import ast as idl_ast
from ... import bind_common, errors, generator_common, parse_common
from ... import syntax as idl_syntax
from ..plugin import BlockDesc, GlobalKeyDesc, IDLPlugin
from . import model as cfg_model

# ============================================================================
# Bound entries
# ============================================================================


@dataclass
class BoundGlobalInitializer:
    """Bound initializer functions for option registration and storage."""

    name: str | None = None
    register: str | None = None
    store: str | None = None


class BoundConfigGlobal:
    """IDL ConfigOption Globals."""

    def __init__(self) -> None:
        """Construct a BoundConfigGlobal."""
        # Other config globals are consumed in bind phase.
        self.initializer: BoundGlobalInitializer | None = None


class BoundConfigOption:
    """IDL ConfigOption setting."""

    def __init__(self) -> None:
        """Construct a BoundConfigOption."""
        self.name: str
        self.short_name: str | None = None
        self.deprecated_name: list[str] = []
        self.deprecated_short_name: list[str] = []

        self.description: idl_ast.Expression | None = None
        self.section: str | None = None
        self.arg_vartype: str | None = None
        self.cpp_vartype: str | None = None
        self.cpp_varname: str | None = None
        self.mod_visibility: str | None = None
        self.condition: idl_ast.Condition | None = None

        self.conflicts: list[str] = []
        self.requires: list[str] = []
        self.hidden: bool = False
        self.redact: bool = False
        self.default: idl_ast.Expression | None = None
        self.implicit: idl_ast.Expression | None = None
        self.source: str | None = None
        self.canonicalize: str | None = None

        self.duplicates_append: bool = False
        self.positional_start: int | None = None
        self.positional_end: int | None = None
        self.validator: idl_ast.Validator | None = None


class _BoundConfigsEntries:
    """A file's bound `configs` entries, and the bound `global.configs` block."""

    def __init__(self) -> None:
        """Construct _BoundConfigsEntries."""
        self.options: list[BoundConfigOption] = []
        self.config_global: BoundConfigGlobal | None = None


def _bound_entries(spec: idl_ast.IDLAST) -> _BoundConfigsEntries:
    """Return the spec's bound config options, creating them on first use."""
    return spec.plugins.setdefault(cfg_model.PLUGIN_NAME, _BoundConfigsEntries())


def bound_initializer(spec: idl_ast.IDLAST) -> BoundGlobalInitializer | None:
    """Return the bound `global.configs.initializer`, or None if the file declared none."""
    config_global = _bound_entries(spec).config_global
    return config_global.initializer if config_global else None


# ============================================================================
# Parser
# ============================================================================


def _parse_initializer(
    ctxt: errors.ParserContext, node: yaml.nodes.ScalarNode | yaml.nodes.MappingNode
) -> cfg_model.GlobalInitializer:
    """Parse a global initializer."""
    init = cfg_model.GlobalInitializer(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    if node.id == "scalar":
        init.name = node.value
        return init

    parse_common.generic_parser(
        ctxt,
        node,
        "initializer",
        init,
        {
            "register": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "store": parse_common.RuleDesc("scalar"),
        },
    )

    return init


def _parse_config_global(
    ctxt: errors.ParserContext, node: yaml.nodes.MappingNode
) -> cfg_model.ConfigGlobal:
    """Parse global settings for config options."""
    config = cfg_model.ConfigGlobal(ctxt.file_name, node.start_mark.line, node.start_mark.column)

    parse_common.generic_parser(
        ctxt,
        node,
        "configs",
        config,
        {
            "section": parse_common.RuleDesc("scalar"),
            "source": parse_common.RuleDesc("scalar_or_sequence"),
            "initializer": parse_common.RuleDesc(
                "scalar_or_mapping", mapping_parser_func=_parse_initializer
            ),
        },
    )

    return config


def _parse_config_option(
    ctxt: errors.ParserContext,
    spec: idl_syntax.IDLSpec,
    name: str,
    node: yaml.nodes.MappingNode | yaml.nodes.ScalarNode | yaml.nodes.SequenceNode,
) -> None:
    """Parse a configs section in the IDL file."""
    if not ctxt.is_mapping_node(node, "configs"):
        return

    option = cfg_model.ConfigOption(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    option.name = name

    parse_common.generic_parser(
        ctxt,
        node,
        "configs",
        option,
        {
            "short_name": parse_common.RuleDesc("scalar"),
            "single_name": parse_common.RuleDesc("scalar"),
            "deprecated_name": parse_common.RuleDesc("scalar_or_sequence"),
            "deprecated_short_name": parse_common.RuleDesc("scalar_or_sequence"),
            "description": parse_common.RuleDesc(
                "scalar_or_mapping", parse_common.RuleDesc.REQUIRED, parse_common.parse_expression
            ),
            "section": parse_common.RuleDesc("scalar"),
            "arg_vartype": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            "cpp_vartype": parse_common.RuleDesc("scalar"),
            "cpp_varname": parse_common.RuleDesc("scalar"),
            "mod_visibility": parse_common.RuleDesc("scalar"),
            "condition": parse_common.RuleDesc(
                "mapping", mapping_parser_func=parse_common.parse_condition
            ),
            "conflicts": parse_common.RuleDesc("scalar_or_sequence"),
            "requires": parse_common.RuleDesc("scalar_or_sequence"),
            "hidden": parse_common.RuleDesc("bool_scalar"),
            "redact": parse_common.RuleDesc("bool_scalar"),
            "default": parse_common.RuleDesc(
                "scalar_or_mapping", mapping_parser_func=parse_common.parse_expression
            ),
            "implicit": parse_common.RuleDesc(
                "scalar_or_mapping", mapping_parser_func=parse_common.parse_expression
            ),
            "source": parse_common.RuleDesc("scalar_or_sequence"),
            "canonicalize": parse_common.RuleDesc("scalar"),
            "duplicate_behavior": parse_common.RuleDesc("scalar"),
            "positional": parse_common.RuleDesc("scalar"),
            "validator": parse_common.RuleDesc(
                "mapping", mapping_parser_func=parse_common.parse_validator
            ),
        },
    )

    parse_common.validate_mod_visibility(ctxt, option.mod_visibility, node)

    cfg_model.entries(spec).options.append(option)


# ============================================================================
# Binder
# ============================================================================


def _is_invalid_config_short_name(name: str) -> bool:
    """Check if a given name is valid as a short name."""
    return ("." in name) or ("," in name)


def _parse_config_option_sources(source_list: list[str]) -> str | None:
    """Parse source list into enum value used by runtime."""
    sources = 0
    if not source_list:
        return None

    for source in source_list:
        if source == "cli":
            sources |= 1
        elif source == "ini":
            sources |= 2
        elif source == "yaml":
            sources |= 4
        else:
            return None

    source_map = [
        "SourceCommandLine",
        "SourceINIConfig",
        "SourceAllLegacy",  # cli + ini
        "SourceYAMLConfig",
        "SourceYAMLCLI",  # cli + yaml
        "SourceAllConfig",  # ini + yaml
        "SourceAll",
    ]
    return source_map[sources - 1]


def _bind_config_option(
    ctxt: errors.ParserContext,
    globals_spec: idl_syntax.Global | None,
    option: cfg_model.ConfigOption,
) -> BoundConfigOption | None:
    """Bind a config setting."""

    node = BoundConfigOption()

    short_name = option.short_name or ""
    if _is_invalid_config_short_name(short_name):
        ctxt.add_invalid_short_name(option, short_name)
        return None

    for name in option.deprecated_short_name:
        if _is_invalid_config_short_name(name):
            ctxt.add_invalid_short_name(option, name)
            return None

    if option.single_name is not None:
        if (len(option.single_name) != 1) or not option.single_name.isalpha():
            ctxt.add_invalid_single_name(option, option.single_name)
            return None

    node.name = option.name
    node.short_name = option.short_name
    node.deprecated_name = option.deprecated_name
    node.deprecated_short_name = option.deprecated_short_name

    if (node.short_name is None) and not _is_invalid_config_short_name(node.name):
        # If the "dotted name" is usable as a "short name", mirror it by default.
        node.short_name = node.name

    if option.single_name:
        # Compose short_name/single_name into boost::program_options format.
        if not node.short_name:
            ctxt.add_missing_short_name_with_single_name(option, option.single_name)
            return None

        node.short_name = node.short_name + "," + option.single_name

    assert option.description is not None  # Required by the parser.
    node.description = bind_common.bind_expression(option.description)
    node.arg_vartype = option.arg_vartype
    node.cpp_vartype = option.cpp_vartype
    node.cpp_varname = option.cpp_varname
    node.mod_visibility = option.mod_visibility
    node.condition = bind_common.bind_condition(option.condition, condition_for="config")

    node.requires = option.requires
    node.conflicts = option.conflicts
    node.hidden = option.hidden
    node.redact = option.redact
    node.canonicalize = option.canonicalize

    if option.default:
        node.default = bind_common.bind_expression(option.default)

    if option.implicit:
        node.implicit = bind_common.bind_expression(option.implicit)

    # Commonly repeated attributes section and source may be set in globals.
    config_global = cfg_model.config_global(globals_spec)
    if config_global:
        node.section = option.section or config_global.section
        source_list = option.source or config_global.source or []
    else:
        node.section = option.section
        source_list = option.source or []

    node.source = _parse_config_option_sources(source_list)
    if node.source is None:
        ctxt.add_bad_source_specifier(option, ", ".join(source_list))
        return None

    if option.duplicate_behavior:
        if option.duplicate_behavior == "append":
            node.duplicates_append = True
        elif option.duplicate_behavior != "overwrite":
            ctxt.add_bad_duplicate_behavior(option, option.duplicate_behavior)
            return None

    if option.positional:
        if not node.short_name:
            ctxt.add_missing_shortname_for_positional_arg(option)
            return None

        # Parse single digit, closed range, or open range of digits.
        spread = option.positional.split("-")
        if len(spread) == 1:
            # Make a single number behave like a range of that number, (e.g. "2" -> "2-2").
            spread.append(spread[0])
        if (len(spread) != 2) or ((spread[0] == "") and (spread[1] == "")):
            ctxt.add_bad_numeric_range(option, "positional", option.positional)
        try:
            node.positional_start = int(spread[0] or "-1")
            node.positional_end = int(spread[1] or "-1")
        except ValueError:
            ctxt.add_bad_numeric_range(option, "positional", option.positional)
            return None

    if option.validator is not None:
        node.validator = bind_common.bind_validator(ctxt, option.validator)
        if node.validator is None:
            return None

    return node


def _bind_config_global(parsed_global: cfg_model.ConfigGlobal) -> BoundConfigGlobal:
    """Bind the `global.configs` block. Section and source are consumed binding each option."""
    bound = BoundConfigGlobal()

    init = parsed_global.initializer
    if init:
        bound.initializer = BoundGlobalInitializer(init.name, init.register, init.store)

    return bound


def _bind_configs(
    ctxt: errors.ParserContext, parsed_spec: idl_syntax.IDLSpec, bound_spec: idl_ast.IDLAST
) -> None:
    """Bind the parsed `global.configs` block and every parsed config option."""
    entries = _bound_entries(bound_spec)

    parsed_global = cfg_model.config_global(parsed_spec.globals)
    if parsed_global:
        entries.config_global = _bind_config_global(parsed_global)

    for option in cfg_model.entries(parsed_spec).options:
        bound = _bind_config_option(ctxt, parsed_spec.globals, option)
        if bound is not None:
            entries.options.append(bound)


# ============================================================================
# Generator
# ============================================================================


def _gen_config_function_declaration(
    writer: generator_common.FileWriter, spec: idl_ast.IDLAST
) -> None:
    """Generate function declarations for config initializers."""

    initializer = bound_initializer(spec)
    if not initializer:
        return

    if initializer.register:
        writer.write_line("Status %s(optionenvironment::OptionSection*);" % (initializer.register))
    if initializer.store:
        writer.write_line("Status %s(const optionenvironment::Environment&);" % (initializer.store))

    if initializer.register or initializer.store:
        writer.write_empty_line()


def _gen_config_option(
    writer: generator_common.FileWriter, opt: BoundConfigOption, section: str
) -> None:
    """Generate Config Option instance."""

    # Derive cpp_vartype from arg_vartype if needed.
    vartype = (
        ("moe::OptionTypeMap<moe::%s>::type" % (opt.arg_vartype))
        if opt.cpp_vartype is None
        else opt.cpp_vartype
    )

    description = opt.description
    assert description is not None  # Bound from a required field.
    with writer.conditional(opt.condition):
        with writer.block(section, ";"):
            writer.write_line(
                ""
                + f".addOptionChaining({generator_common.encaps(opt.name)},"
                + f"                   {generator_common.encaps(opt.short_name)},"
                + f"                   moe::{opt.arg_vartype},"
                + f"                   {generator_common.get_expression(description)},"
                + f"                   {generator_common.encaps_list(opt.deprecated_name)},"
                + f"                   {generator_common.encaps_list(opt.deprecated_short_name)})"
            )
            writer.write_line(f".setSources(moe::{opt.source})")
            if opt.hidden:
                writer.write_line(".hidden()")
            if opt.redact:
                writer.write_line(".redact()")
            for requires in opt.requires:
                writer.write_line(".requiresOption(%s)" % (generator_common.encaps(requires)))
            for conflicts in opt.conflicts:
                writer.write_line(".incompatibleWith(%s)" % (generator_common.encaps(conflicts)))
            if opt.default:
                writer.write_line(
                    ".setDefault(moe::Value(%s))" % (generator_common.get_expression(opt.default))
                )
            if opt.implicit:
                writer.write_line(
                    ".setImplicit(moe::Value(%s))" % (generator_common.get_expression(opt.implicit))
                )
            if opt.duplicates_append:
                writer.write_line(".composing()")
            if (opt.positional_start is not None) and (opt.positional_end is not None):
                writer.write_line(
                    ".positional(%d, %d)" % (opt.positional_start, opt.positional_end)
                )
            if opt.canonicalize:
                writer.write_line(".canonicalize(%s)" % opt.canonicalize)

            if opt.validator:
                if opt.validator.callback:
                    writer.write_line(
                        f".addConstraint(new moe::CallbackKeyConstraint<{vartype}>({generator_common.encaps(opt.name)}, {opt.validator.callback}))"
                    )

                if (
                    (opt.validator.gt is not None)
                    or (opt.validator.lt is not None)
                    or (opt.validator.gte is not None)
                    or (opt.validator.lte is not None)
                ):
                    gt = (
                        "boost::none"
                        if opt.validator.gt is None
                        else generator_common.get_expression(opt.validator.gt)
                    )
                    lt = (
                        "boost::none"
                        if opt.validator.lt is None
                        else generator_common.get_expression(opt.validator.lt)
                    )
                    gte = (
                        "boost::none"
                        if opt.validator.gte is None
                        else generator_common.get_expression(opt.validator.gte)
                    )
                    lte = (
                        "boost::none"
                        if opt.validator.lte is None
                        else generator_common.get_expression(opt.validator.lte)
                    )
                    writer.write_line(
                        f".addConstraint(new moe::BoundaryKeyConstraint<{vartype}>({generator_common.encaps(opt.name)}, {gt}, {lt}, {gte}, {lte}))"
                    )

    writer.write_empty_line()


def _gen_config_options_register(
    writer: generator_common.FileWriter,
    root_opts: list[BoundConfigOption],
    sections: dict[str, list[BoundConfigOption]],
    returns_status: bool,
) -> None:
    writer.write_line(
        "namespace moe = ::mongo::optionenvironment;  // NOLINT(misc-unused-alias-decls)"
    )
    writer.write_empty_line()

    for opt in root_opts:
        _gen_config_option(writer, opt, "options")

    for section_name, section_opts in sections.items():
        with writer.block("{", "}"):
            writer.write_line(
                "moe::OptionSection section(%s);" % (generator_common.encaps(section_name))
            )
            writer.write_empty_line()

            for opt in section_opts:
                _gen_config_option(writer, opt, "section")

            writer.write_line("auto status = options.addSection(section);")

            if returns_status:
                with writer.block("if (!status.isOK()) {", "}"):
                    writer.write_line("return status;")
            else:
                writer.write_line("uassertStatusOK(status);")

        writer.write_empty_line()
    if returns_status:
        writer.write_line("return Status::OK();")


def _gen_config_options_store(
    writer: generator_common.FileWriter,
    configs: list[BoundConfigOption],
    return_status: bool,
) -> None:
    # Setup initializer for storing configured options in their variables.
    writer.write_line(
        "namespace moe = ::mongo::optionenvironment;  // NOLINT(misc-unused-alias-decls)"
    )
    writer.write_empty_line()

    for opt in configs:
        if opt.cpp_varname is None:
            continue

        vartype = (
            ("moe::OptionTypeMap<moe::%s>::type" % (opt.arg_vartype))
            if opt.cpp_vartype is None
            else opt.cpp_vartype
        )
        with writer.conditional(opt.condition):
            with writer.block("if (params.count(%s)) {" % (generator_common.encaps(opt.name)), "}"):
                writer.write_line(
                    "%s = params[%s].as<%s>();"
                    % (opt.cpp_varname, generator_common.encaps(opt.name), vartype)
                )
        writer.write_empty_line()

    if return_status:
        writer.write_line("return Status::OK();")


def _gen_config_options(
    writer: generator_common.FileWriter, spec: idl_ast.IDLAST, header_file_name: str
) -> None:
    """Generate Config Option instances."""
    options = _bound_entries(spec).options

    has_storage_targets = False
    for opt in options:
        if opt.cpp_varname is not None:
            has_storage_targets = True
            if opt.cpp_vartype is not None:
                with writer.conditional(opt.condition, preprocessor_only=True):
                    init = ("{%s}" % (opt.default.expr)) if opt.default else ""
                    writer.write_line("%s %s%s;" % (opt.cpp_vartype, opt.cpp_varname, init))

    writer.write_empty_line()

    root_opts: list[BoundConfigOption] = []
    sections: dict[str, list[BoundConfigOption]] = {}
    for opt in options:
        if opt.section:
            try:
                sections[opt.section].append(opt)
            except KeyError:
                sections[opt.section] = [opt]
        else:
            root_opts.append(opt)

    initializer = bound_initializer(spec)

    blockname = (initializer and initializer.name) or (
        "idl_" + hashlib.sha1(header_file_name.encode()).hexdigest()
    )

    if initializer and initializer.register:
        with writer.block(
            "Status %s(optionenvironment::OptionSection* options_ptr) {" % initializer.register,
            "}",
        ):
            writer.write_line("auto& options = *options_ptr;")
            _gen_config_options_register(writer, root_opts, sections, True)
    else:
        with writer.gen_namespace_block(""):
            with writer.block(
                "MONGO_MODULE_STARTUP_OPTIONS_REGISTER(%s)(InitializerContext*) {" % (blockname),
                "}",
            ):
                writer.write_line("auto& options = optionenvironment::startupOptions;")
                _gen_config_options_register(writer, root_opts, sections, False)

    writer.write_empty_line()

    if has_storage_targets:
        if initializer and initializer.store:
            with writer.block(
                "Status %s(const optionenvironment::Environment& params) {" % initializer.store,
                "}",
            ):
                _gen_config_options_store(writer, options, True)
        else:
            with writer.gen_namespace_block(""):
                with writer.block(
                    "MONGO_STARTUP_OPTIONS_STORE(%s)(InitializerContext*) {" % (blockname), "}"
                ):
                    # If all options are guarded by non-passing #ifdefs, then params will be unused.
                    writer.write_line(
                        "[[maybe_unused]] const auto& params = optionenvironment::startupOptionsParsed;"
                    )
                    _gen_config_options_store(writer, options, False)

        writer.write_empty_line()


# ============================================================================
# Plugin
# ============================================================================


class ConfigsPlugin(IDLPlugin):
    """The `configs` block and the `global.configs` key."""

    @property
    def name(self) -> str:
        return "configs"

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        return (BlockDesc("configs", _parse_config_option),)

    @property
    def global_keys(self) -> tuple[GlobalKeyDesc, ...]:
        return (GlobalKeyDesc(cfg_model.GLOBAL_KEY, _parse_config_global),)

    @property
    def after(self) -> tuple[str, ...]:
        # Config options are emitted after every contributed server parameter, which is where the
        # core generator emitted them before this plugin existed.
        return ("server_parameters",)

    def bind_entries(
        self,
        ctxt: errors.ParserContext,
        parsed_spec: idl_syntax.IDLSpec,
        bound_spec: idl_ast.IDLAST,
    ) -> None:
        _bind_configs(ctxt, parsed_spec, bound_spec)

    def has_mod_visibility(self, spec: idl_ast.IDLAST) -> bool:
        return any(opt.mod_visibility for opt in _bound_entries(spec).options)

    def header_includes(self, spec: idl_ast.IDLAST) -> list[str]:
        """Contribute the header includes a file's config options need."""
        if not _bound_entries(spec).options:
            return []

        includes = ["mongo/util/options_parser/option_description.h"]
        initializer = bound_initializer(spec)
        if initializer and (initializer.register or initializer.store):
            includes.append("mongo/util/options_parser/option_section.h")
            includes.append("mongo/util/options_parser/environment.h")
        return includes

    def source_includes(self, spec: idl_ast.IDLAST) -> list[str]:
        """Contribute the source includes a file's config options need."""
        if not _bound_entries(spec).options:
            return []

        return [
            "mongo/util/options_parser/option_section.h",
            "mongo/util/options_parser/startup_option_init.h",
            "mongo/util/options_parser/startup_options.h",
        ]

    def emit_header(
        self, spec: idl_ast.IDLAST, header_writer: generator_common.HeaderFileWriter
    ) -> None:
        """Emit the default constant and extern declaration for every config option."""
        options = _bound_entries(spec).options
        if not options:
            return

        for opt in options:
            header_writer.gen_exported_constexpr(
                opt.name, "Default", opt.default, opt.condition, opt.mod_visibility
            )
            header_writer.gen_extern_declaration(
                opt.cpp_vartype, opt.cpp_varname, opt.condition, opt.mod_visibility
            )
        _gen_config_function_declaration(header_writer, spec)

    def emit_source(
        self,
        spec: idl_ast.IDLAST,
        source_writer: generator_common.FileWriter,
        header_file_name: str,
    ) -> None:
        """Emit the option registration and storage functions."""
        if _bound_entries(spec).options:
            _gen_config_options(source_writer, spec, header_file_name)
