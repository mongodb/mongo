Building MongoDB
================

Please note that prebuilt binaries are available on
[mongodb.org](http://www.mongodb.org/downloads) and may be the easiest
way to get started, rather than building from source.

To build MongoDB, you will need:

* A modern C++ compiler capable of compiling C++20. One of the following is required:
    * GCC 11.3 or newer
    * Clang 12.0 (or Apple XCode 13.0 Clang) or newer
    * Visual Studio 2022 version 17.0 or newer (See Windows section below for details)
* On Linux and macOS, the libcurl library and header is required. MacOS includes libcurl.
    * Fedora/RHEL - `dnf install libcurl-devel`
    * Ubuntu/Debian - `libcurl-dev` is provided by three packages. Install one of them:
      * `libcurl4-openssl-dev`
      * `libcurl4-nss-dev`
      * `libcurl4-gnutls-dev`
    * On Ubuntu, the lzma library is required. Install `liblzma-dev`
    * On Amazon Linux, the xz-devel library is required. `yum install xz-devel`
* Python 3.7.x and Pip modules:
  * See the section "Python Prerequisites" below.
* About 13 GB of free disk space for the core binaries (`mongod`,
  `mongos`, and `mongo`) and about 600 GB for the install-all target.

MongoDB supports the following architectures: arm64, ppc64le, s390x,
and x86-64.  More detailed platform instructions can be found below.


MongoDB Tools
--------------

The MongoDB command line tools (`mongodump`, `mongorestore`,
`mongoimport`, `mongoexport`, etc) have been rewritten in
[Go](http://golang.org/) and are no longer included in this
repository.

The source for the tools is now available at
[mongodb/mongo-tools](https://github.com/mongodb/mongo-tools).


Python Prerequisites
---------------

In order to build MongoDB, Python 3.7+ is required, and several Python
modules must be installed. Python 3 is included in macOS 10.15 and later.
For earlier macOS versions, Python 3 can be installed using Homebrew or
MacPorts or similar.

To install the required Python modules, run:

    $ python3 -m pip install -r etc/pip/compile-requirements.txt

Installing the requirements inside a python3 based virtualenv
dedicated to building MongoDB is recommended.

Note: In order to compile C-based Python modules, you'll also need the
Python and OpenSSL C headers. Run:

* Fedora/RHEL - `dnf install python3-devel openssl-devel`
* Ubuntu (20.04 and newer)/Debian (Bullseye and newer) - `apt install python-dev-is-python3 libssl-dev`
* Ubuntu (18.04 and older)/Debian (Buster and older) - `apt install python3.7-dev libssl-dev`


SCons
---------------

If you only want to build the database server `mongod`:

    $ python3 buildscripts/scons.py install-mongod

***Note***: For C++ compilers that are newer than the supported
version, the compiler may issue new warnings that cause MongoDB to
fail to build since the build system treats compiler warnings as
errors. To ignore the warnings, pass the switch
`--disable-warnings-as-errors` to scons.

    $ python3 buildscripts/scons.py install-mongod --disable-warnings-as-errors

***Note***: On memory-constrained systems, you may run into an error such as `g++: fatal error: Killed signal terminated program cc1plus`. To use less memory during building, pass the parameter `-j1` to scons. This can be incremented to `-j2`, `-j3`, and higher as appropriate to find the fastest working option on your system.

    $ python3 buildscripts/scons.py install-mongod -j1

To install `mongod` directly to `/opt/mongo`

    $ python3 buildscripts/scons.py DESTDIR=/opt/mongo install-mongod

To create an installation tree of the servers in `/tmp/unpriv` that
can later be copied to `/usr/priv`

    $ python3 buildscripts/scons.py DESTDIR=/tmp/unpriv PREFIX=/usr/priv install-servers

If you want to build absolutely everything (`mongod`, `mongo`, unit
tests, etc):

    $ python3 buildscripts/scons.py install-all-meta


SCons Targets
--------------

The following targets can be named on the scons command line to build and
install a subset of components:

* `install-mongod`
* `install-mongos`
* `install-core` (includes *only* `mongod` and `mongos`)
* `install-servers` (includes all server components)
* `install-devcore` (includes `mongod`, `mongos`, and `jstestshell` (formerly `mongo` shell))
* `install-all` (includes a complete end-user distribution and tests)
* `install-all-meta` (absolutely everything that can be built and installed)

***NOTE***: The `install-core` and `install-servers` targets are *not*
guaranteed to be identical. The `install-core` target will only ever include a
minimal set of "core" server components, while `install-servers` is intended
for a functional end-user installation. If you are testing, you should use the
`install-core` or `install-devcore` targets instead.

Where to find Binaries
----------------------

The build system will produce an installation tree into
`$DESTDIR/$PREFIX`. `DESTDIR` by default is `build/install` while
`PREFIX` is by default empty. This means that with all of the listed
targets all built binaries will be in `build/install/bin` by default.


Windows
--------------

Build requirements:
* Visual Studio 2022 version 17.0 or newer
* Python 3.7

Or download a prebuilt binary for Windows at www.mongodb.org.


Debian/Ubuntu
--------------

To install dependencies on Debian or Ubuntu systems:

    # apt-get install build-essential


OS X
--------------

Install Xcode 13.0 or newer.

The macOS build profiles and Evergreen builds use Clang 12.0.1, matching Linux
toolchain v4, and a separately pinned LLD 19.1.7 linker on both x86_64 and arm64.
The archives are selected by host architecture. The installed developer tools
supply the macOS SDK and Apple-specific utilities; the build profiles do not select an Xcode version.

The first SCons invocation downloads and extracts the checksum-verified compiler
and linker archives under `build/llvm-macos/`; later invocations reuse complete
installations. No Homebrew LLVM or LLD is required. Set `LLVM_PATH` to override
the compiler installation containing `bin/clang` and `bin/clang++`. Set `LLD_PATH`
to override the linker installation containing `bin/ld64.lld`. A compiler override
still uses the pinned LLD unless a linker override is also supplied.

The linker is reused from the same LLVM 19.1.7 archives consumed by newer release
branches; Clang and compiler resources still come from the LLVM 12.0.1 archive.
The installer creates a `ld64.lld.darwinnew` wrapper for Clang 12's driver. It
selects modern Mach-O platform arguments and dispatches to LLD 19's `ld64.lld`.
LLD 19 supports ARM64 and newer SDK text-stub formats, including TBD v5. Changing
the installed SDK still requires compatibility validation. LTO uses the selected
linker's LLVM optimizer, which is newer than Clang 12's compiler optimizer.
The LLVM profiles supply the deployment-version macro expected by newer SDK
availability headers when the compiler only defines its macOS-specific equivalent.

SCons identifies the selected LLD flavor so Clang emits the corresponding platform
flags. It enables `-bind_at_load` only when the selected linker supports it.
LLD 19 does not implement this option. SCons warns when eager binding is
unavailable; missing function symbols in dependent libraries may then be detected
when called rather than at program startup.
The minimal archives include builtins and profiling runtimes. For sanitizer
builds, use Xcode or an `LLVM_PATH` installation containing the needed runtimes.

The toolchain can also be selected explicitly with
`--variables-files=etc/scons/llvm_macosx.vars` for x86_64 or
`--variables-files=etc/scons/llvm_macosx_arm.vars` for arm64. To use the Xcode
compiler, select the corresponding `xcode_macosx.vars` or `xcode_macosx_arm.vars`
file instead. Command-line `CC`, `CXX`, and compiler/linker flag settings retain
their normal SCons precedence.

FreeBSD
--------------

Install the following ports:

  * `devel/libexecinfo`
  * `lang/llvm70`
  * `lang/python`

Add `CC=clang12 CXX=clang++12` to the `scons` options, when building.


OpenBSD
--------------
Install the following ports:

  * `devel/libexecinfo`
  * `lang/gcc`
  * `lang/python`
