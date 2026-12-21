# IDL compiler plugins

A plugin is a self-contained grammar that plugs into the IDL compiler. The compiler runs a fixed
pipeline (parse, bind, generate) and consults the plugin registry at each stage.

This README explains how to write a new plugin. The smallest complete example to read first is
`feature_flags/`.

## The shape of a plugin

A plugin is a subdirectory of this one, holding everything about that grammar:

```
plugins/my_things/
    __init__.py   re-exports the plugin class, MyThingsPlugin
    stages.py     the parser, binder and generator functions, then the IDLPlugin subclass
    model.py      the parsed entries, with their accessor
```

`model.py` holds the parsed entries (what the parser produces) and the `entries(spec)` accessor that
stores them. It is the part of a plugin that outside code imports, such as the compatibility checker
and `lib.py`. The bound entries (what the binder produces), and their private accessor
(`_bound_entries(spec)`, or `_bound_params(spec)` when a plugin binds only a list) live in
`stages.py`, since only the plugin's own binder and generator use them. Both halves often want the
same class name (`ServerParameter` is both the parsed entry and the bound one), so the rule is: the
parsed class keeps the plain name, and a bound class gets a `Bound` prefix (`BoundServerParameter`).
The parsed accessor is the public `entries`, and the bound one is private to `stages.py`.

Each plugin's `__init__.py` holds no logic and defines nothing: it only re-exports the plugin class
(`ConfigsPlugin`, `FeatureFlagsPlugin`, `ServerParametersPlugin`), and nothing else. The `stages.py`
module (`my_things/stages.py`) holds the plugin's behavior: the bound entries, the parse functions
(YAML node -> parsed entry), the binder functions (parsed entry -> bound entry, with validation),
and for a plugin whose generated code is more than a few lines, the emission functions, each in its
own section of the module. It ends with the `IDLPlugin` subclass, whose methods call those
functions. The module creates no instance: `registry.py` constructs one of each plugin and lists
them in `REGISTRY`. The parent `__init__.py` also only re-exports: the framework types live in
`plugin.py`, and the registry and the dispatch through it live in `registry.py`.

The sections of `stages.py` and `model.py` mirror the core's own `parser.py`, `syntax.py`, `ast.py`
and `binder.py`, one pipeline stage each. `configs/` is the fullest example: a top-level block, a
key under `global`, its own binder and its own generator section. A plugin that owns no grammar
needs no subdirectory, and can be a single module that leaves `blocks` empty.

Outside code never imports a plugin module's functions and there is no `PLUGIN` global to reach for.
The plugin module's functions are all underscore-private; only the class, and the bound entries
defined next to it, are public. The registry owns the instances and hands them out by name through
`registry.get_plugin(name)`, which returns an `IDLPlugin`; an unknown name raises `KeyError`.
Outside code uses a plugin only through the `IDLPlugin` stage interface, so there is no
plugin-specific API to down-cast to. A question about a plugin's own data (whether a parsed feature
flag is enabled by default, say) is a method on that data, `FeatureFlag.is_enabled_by_default()` in
`model.py`, not on the plugin. `model.py` stays public, since outside code legitimately imports
those types.

```python
from ..plugin import BlockDesc, IDLPlugin
from . import model as my_thing_model


def _bind_my_thing(
    ctxt: errors.ParserContext, thing: my_thing_model.MyThing
) -> BoundMyThing:
    """Validate one parsed entry and lower it to its bound form."""
    ...


def _parse_my_things(
    ctxt: errors.ParserContext, spec: syntax.IDLSpec, name: str, node: Any
) -> None:
    """Parse one named entry of the `my_things` block."""
    if not ctxt.is_mapping_node(node, "my_things"):
        return

    thing = my_thing_model.MyThing(ctxt.file_name, node.start_mark.line, node.start_mark.column)
    thing.name = name

    parse_common.generic_parser(
        ctxt,
        node,
        "my_things",
        thing,
        {
            "description": parse_common.RuleDesc("scalar", parse_common.RuleDesc.REQUIRED),
            ...
        },
    )

    my_thing_model.entries(spec).things.append(thing)


class MyThingsPlugin(IDLPlugin):
    @property
    def name(self) -> str:
        return "my_things"

    @property
    def blocks(self) -> tuple[BlockDesc, ...]:
        return (BlockDesc("my_things", _parse_my_things),)

    def bind_entries(
        self, ctxt: errors.ParserContext, parsed_spec: syntax.IDLSpec, bound_spec: ast.IDLAST
    ) -> None:
        """Lower parsed entries into the plugin's bound entries."""
        for thing in my_thing_model.entries(parsed_spec).things:
            _bound_entries(bound_spec).things.append(
                _bind_my_thing(ctxt, thing)
            )
```

Each plugin subclasses `IDLPlugin`, in `plugin.py`. `name` is abstract, so a plugin that forgets it
fails when it is created. `name`, `blocks`, `global_keys` and `after` are read-only properties,
which a subclass overrides with its own `@property`; the last three default to empty. Every stage is
a method with a default that does nothing, so a plugin overrides only the stages it takes part in.
Each piece:

- `blocks`: the top-level IDL blocks the plugin owns, as `BlockDesc` entries. The parse entry
  receives one named entry of the block and appends a `syntax` node to the plugin's parsed entries.
  Shared sub-grammar helpers (`parse_expression`, `parse_condition`, `parse_validator`,
  `validate_mod_visibility`) live in `parse_common.py` and are imported at module level.
- `forward_compatible_only` on a `BlockDesc`: set it for blocks that must be silently skipped when
  parsing with `parse_non_forward_compatible_section=False`.
- Plugin storage: parsed entries go into `spec.plugins[name]` through the grammar's `entries`
  accessor, and bound entries into `bound_spec.plugins[name]` through its `_bound_entries` accessor.
- `merge_imported_entries(root_spec, imported_spec)`: override it to merge entries parsed from
  imported files into the importing file's spec; by default imported entries are dropped.
- `bind_entries(ctxt, parsed_spec, bound_spec)`: validates parsed entries and creates them into the
  bound spec. Error reporting goes through the `ctxt.add_*` helpers in `../errors.py`.
- `after`: names of plugins that must come before this one. This is the one explicit ordering
  relation among plugins, and it is independent of which plugin imports which. `sorted_registry`
  derives one order at import from these edges, which must form an acyclic graph, and that order is
  the bind order, the generator order, and the order of contributed parameters (see below). Plugins
  the edges leave unordered sort by name.

## Code generation

### Server parameters

Entries that generate as server parameters (server parameters and feature flags both do) lower to
`server_parameters.stages.BoundServerParameter`. The `server_parameters` plugin owns that type, and
a plugin that lowers to it imports it from there; `feature_flags` is the one that does today. The
type names no other plugin's grammar, so a plugin whose parameters must generate differently says so
through its generic fields rather than adding one of its own:

- `cpp_storage_class`: the `ServerParameter` subclass that wraps the parameter's storage,
  constructed as `cpp_storage_class(name, &cpp_varname)`. The feature flags plugin sets it to
  `FeatureFlagServerParameter`; unset, the generator uses `IDLServerParameterWithStorage`.
- `extra_header_includes`: headers the parameter's generated code needs, merged into the file's
  include list and deduplicated.

A plugin contributes its entries by appending them, as it binds, to the shared list that
`server_parameters.model.contributions(bound_spec)` returns. Because `bind_all` walks the registry
in order, the contributions come out in registry order too. the generator section of
`server_parameters/stages.py` emits them all from one place, which it must: a file's parameters
register in a single `MONGO_SERVER_PARAMETER_REGISTER` block, so no plugin can emit its own. Use
`after` to pin the relative order of two contributing plugins, since it determines the order of the
generated declarations.

Gathering at bind time rather than at generation time is deliberate: it means the emitting plugin
reads the contributions from the spec and never imports the registry that would import it back.

### Generator methods

Override any of these four methods on the plugin. Each receives the bound spec and, for the emit
methods, the writer to emit through:

- `header_includes(spec) -> list[str]`: extra header includes, sorted in with the rest.
- `source_includes(spec) -> list[str]`: same for the source file.
- `emit_header(spec, header_writer)`: runs inside the file's namespace block, after structs. Plugins
  emit in registry order, so `after` decides which plugin's declarations come first.
- `emit_source(spec, source_writer, header_file_name)`: runs at the same position in the source
  file.

## Import rules

The core modules (`parser.py`, `binder.py`, `generator.py`) import this plugin at module level, so
plugin modules must not import them, directly or through a method body, or the imports cycle.
Helpers that both the core and plugins need live in modules the core and plugins both import:

- `parse_common.py`: parsing helpers shared by the parser and plugins.
- `bind_common.py`: binding helpers shared by the binder and plugins.
- `generator_common.py`: C++ emission helpers shared by the generator and plugins, and the writer
  protocols the generator methods are typed against.
- `common.py`: naming and C++ attribute helpers (`get_constant`, `make_mod_tag`).

Generator methods receive the file writer as a `generator_common.FileWriter` (or `HeaderFileWriter`)
and call only the methods that protocol declares, so plugins need no generator import; the
generator's writer classes satisfy the protocol structurally. A plugin must not reach past it. If a
plugin needs something that is private to a core module, make it public in one of the shared modules
above instead of importing the core module.

Plugin modules may import `errors`, `syntax`, `ast`, `common`, `parse_common`, `bind_common` and
`generator_common` at module level. Note that a grammar module sits two levels below `idl/`, so
those are `from ... import`. A module that needs both the core `ast` or `syntax` and its own
plugin's must alias the core one (as `idl_ast` and `idl_syntax`) to keep the two apart.

A plugin's own `model` is imported with a short prefix alias: `from . import model as cfg_model` in
`configs/`, `ff_model` in `feature_flags/`, `sp_model` in `server_parameters/`. Code outside the
plugin uses the same alias (`sp_model.entries(spec)`, `sp_model.ServerParameter`), so a name reads
the same everywhere. A plugin that imports another's model aliases it the same way. The bound
entries are defined in a plugin's own `stages.py`, so another plugin that needs one imports that
module (`feature_flags` imports `server_parameters.stages` as `sp_stages`).

A plugin imports another plugin only for a type the other one owns. `feature_flags` imports
`server_parameters` for the `BoundServerParameter` it lowers to, and never the reverse.

## Reserved methods

Three more methods exist for grammars that need more than the built-in plugins use:

- `dispatch_fallback(ctxt, name, node) -> bool`: called from the top-level dispatch for unclaimed
  block names. Return True after handling (for example, reporting a recognized but unsupported
  block).
- `validate_file(ctxt, file_name)`: runs at the end of parsing a file, for file-naming policy (the
  metrics grammar enforces its `*_metrics.idl` suffix here).
- `has_mod_visibility(spec) -> bool`: called from the generator's module-tag scan over the bound
  spec, for plugins whose bound entries can carry a module visibility tag. Defaults to False.

## Keys under `global`

A plugin may also own a key inside the core `global` block, by passing `global_keys`:

```python
global_keys=(GlobalKeyDesc("configs", parse_config_global),)
```

The core parser splices these into its own `global` rules, so the key is parsed with the same
machinery as `cpp_namespace`. The parsed value lands on the `Global` object under that name, which
means the key shares one namespace with the core's keys and with every other plugin's:
`sorted_registry` raises if two plugins claim the same one, but nothing stops a plugin from claiming
a core key, so pick a name that matches the plugin. Read the value back through an accessor of your
own rather than touching `Global` (the configs plugin has `config_global()`), and bind it in
`bind_entries` -- `_bind_globals` has already run by then.

Output file naming (`foo.idl` to `foo_gen.h`/`foo_gen.cpp`) is decided in `../compiler.py` and
`bazel/mongo_src_rules.bzl`, not in plugins. A plugin that needs different output naming must extend
those too.

## Tests

A plugin brings its own parser, binder and generator tests in one file,
`buildscripts/idl/tests/plugins/test_<plugin>.py`, named for the plugin directory it covers. The
`plugins/` test directory is a package and needs an `__init__.py`, or unittest discovery silently
skips it. The tests reuse the shared harness in `buildscripts/idl/tests/testcase.py`, imported
relatively:

```python
from .. import testcase
from ..context import idl


class TestMyThingsBinder(testcase.IDLTestcase):
    ...
```

Each plugin's tests render their IDL with `entry_builder` (`tests/plugins/idl_documents.py`) from
one base entry stated once at the top of the plugin's test file; a case lists only what differs from
that entry, and passing `None` for a field drops it. Binder and parser tests are tables of such
cases iterated with `subTest`, and generator tests make one call to a helper that holds the shared
assertions.

Use the helpers on `testcase.IDLTestcase`: `assert_parse`, `assert_bind`, `assert_bind_fail`, and
`assert_generate`. Write tests for: parse failures with exact error IDs, binder validation, and the
generated code.

The core compiler's tests live in `buildscripts/idl/tests/`, and `test_plugin_interactions.py` there
tests the built-in plugins together end to end: behavior that no single plugin owns, such as
emission in `REGISTRY` order, feature flags registering as server parameters, and imported blocks
being dropped.

Run the core tests and every plugin's tests (all under `buildscripts/idl/tests/`) from the repo root
with:

```
python -m unittest discover -s buildscripts/idl/tests -p 'test_*.py' -t .
```
