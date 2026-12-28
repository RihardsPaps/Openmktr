# SPDX-License-Identifier: MPL-2.0
"""Regression cases from the GNU Make workflow review, with no Make dependency."""

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = str(Path(os.environ.get("OMKTR_BINARY", ROOT / "omktr")).resolve())
ENGINES = ((), ("--ninja",), ("--emit-ninja=graph",))
DIRECT, MANAGED, EXPORT = ENGINES


class Workflows(unittest.TestCase):
    def tree(self, makefile, **files):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cwd = Path(tmp.name)
        if makefile is not None:
            (self.cwd / "Makefile").write_text(makefile)
        for i, (name, data) in enumerate(files.items()):
            path = self.cwd / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(data)
            os.utime(path, (1700000000 + i,) * 2)

    def invoke(self, *args, status=0):
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("MAKE", "KATI_", "OMKTR_"))}
        p = subprocess.run(args, cwd=self.cwd, env=env, capture_output=True,
                           text=True, timeout=45)
        self.assertEqual(p.returncode, status, (args, p.stdout, p.stderr))
        return p

    def build(self, mode, *args, status=0):
        p = self.invoke(BINARY, *mode, "-j4", *args, status=status)
        if mode == EXPORT and not status:
            return self.invoke("sh", "graph/ninja.sh", "-j4")
        return p

    def test_01_failed_required_include(self):
        for mode in ENGINES:
            for exists in (False, True):
                with self.subTest(mode=mode, exists=exists):
                    files = {"cfg.mk": "NAME=stale\n"} if exists else {}
                    files["cfg.in"] = "NAME=new\n"
                    self.tree("include cfg.mk\ncfg.mk: cfg.in\n\tfalse\n"
                              "all:\n\techo $(NAME) > result\n", **files)
                    self.build(mode, "-k", "all", status=1 if mode == EXPORT else 2)
                    self.assertFalse((self.cwd / "result").exists())

    def test_02_group_member_age(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("result: b\n\tcp b result\na b &: src\n\tcp src a; cp src b\n",
                          src="new", a="new", result="old", b="new")
                if mode == DIRECT:
                    self.build(mode, "-q", "result", status=1)
                self.build(mode, "result")
                self.assertEqual((self.cwd / "result").read_text(), "new")

    def test_03_precious_peer(self):
        for mode in ENGINES:
            for goal in ("a", "b"):
                with self.subTest(mode=mode, goal=goal):
                    self.tree(".DELETE_ON_ERROR:\n.PRECIOUS: b\na b &: src\n"
                              "\tcp src a; cp src b; false\n", src="new")
                    if mode == EXPORT:
                        self.invoke(BINARY, *mode, goal)
                        self.invoke("sh", "graph/ninja.sh", status=1)
                    else:
                        self.build(mode, goal, status=2)
                    self.assertFalse((self.cwd / "a").exists())
                    self.assertEqual((self.cwd / "b").read_text(), "new")

    def test_04_preview_tool_argument(self):
        self.tree('all:\n\t@printf "%s" "$(TOOL)" > choice\n'
                  '\t@echo KATI_DEPTH=1 > depth\n\t+@echo yes > forced\n')
        self.build(DIRECT, "-n", "TOOL=" + BINARY, "all")
        for name in ("choice", "depth"):
            self.assertFalse((self.cwd / name).exists())
        self.assertTrue((self.cwd / "forced").exists())

    def test_05_preview_touch(self):
        for flags in (("-nt",), ("-t", "-n")):
            self.tree("app: src\n\tcp src app\n", app="old", src="new")
            path = self.cwd / "app"
            before = path.stat().st_mtime_ns
            self.assertIn("touch app", self.build(DIRECT, *flags, "app").stdout)
            self.assertEqual(before, path.stat().st_mtime_ns)
            self.build(DIRECT, "app")
            self.assertEqual(path.read_text(), "new")
            path.unlink()
            self.build(DIRECT, *flags, "app")
            self.assertFalse(path.exists())

    def test_06_implicit_compile(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("COMPILE.c = clang -DMESSAGE=42 -c\n"
                          "app: app.o\n\tclang app.o -o app\n",
                          **{"app.c": "#ifndef MESSAGE\n#define MESSAGE 0\n#endif\n"
                                      "int main(void){return MESSAGE;}\n"})
                self.build(mode, "app")
                self.invoke("./app", status=42)

    def test_07_intermediate_ownership(self):
        for mode in ENGINES:
            for goals, existing in [(("obj",), False), (("app", "obj"), False),
                                    (("app",), True), (("app",), False)]:
                with self.subTest(mode=mode, goals=goals, existing=existing):
                    files = {"obj": "old"} if existing else {}
                    self.tree(".INTERMEDIATE: obj\napp: obj\n\tcp obj app\n"
                              "obj: src\n\tcp src obj\n", **files, src="new")
                    self.build(mode, *goals)
                    obj = self.cwd / "obj"
                    if existing or "obj" in goals:
                        self.assertEqual(obj.read_text(), "new")
                    else:
                        self.assertFalse(obj.exists())
                        obj.write_text("retained")
                        self.build(mode, *goals)
                        self.assertEqual(obj.read_text(), "retained")

    def test_08_staged_inventory(self):
        for mode in (MANAGED, EXPORT):
            with self.subTest(mode=mode):
                self.tree("install: stage/usr/lib\nstage/usr/lib:\n"
                          "\tmkdir -p $@\n\techo ok > $@/data\n")
                stage = self.cwd / "stage"
                (stage / "usr/lib").mkdir(parents=True)
                (stage / "usr/lib/data").write_text("ok")
                for attempt in range(3):
                    self.build(mode, "install")
                    self.assertEqual([p.name for p in stage.rglob("*") if p.is_file()],
                                     ["data"])
                    if attempt == 1:
                        shutil.rmtree(stage)

    def test_09_pending_includes(self):
        for target in ("new", "unknown"):
            self.tree("include cfg.mk\ncfg.mk: cfg.in\n\tcp cfg.in cfg.mk\n"
                      "all: $(TARGET)\nnew:\n\techo new > new\n",
                      **{"cfg.mk": "TARGET=old\n", "old": "ok",
                         "cfg.in": f"TARGET={target}\n"})
            self.build(DIRECT, "-q", "all", status=1)
            for mode in (DIRECT, MANAGED):
                self.assertIn("cfg.mk", self.build(mode, "-n", "all", status=2).stderr)
                self.assertEqual((self.cwd / "cfg.mk").read_text(), "TARGET=old\n")
            self.build(DIRECT, "all", status=0 if target == "new" else 2)

    def test_10_optional_include(self):
        for mode in ENGINES:
            for rule in ("build.d: gone.c\n\tcp $< $@", "build.d:\n\tfalse"):
                with self.subTest(mode=mode, rule=rule):
                    self.tree("-include build.d\n" + rule + "\n"
                              "include now.mk\nnow.mk:\n\techo OK=yes > $@\n"
                              "clean:\n\techo $(OK) > result\n")
                    self.build(mode, "clean")
                    self.assertEqual((self.cwd / "result").read_text(), "yes\n")
                    self.build(mode, "build.d", status=1 if mode == EXPORT else 2)

    def test_11_preview_chain(self):
        for mode in (DIRECT, MANAGED):
            self.tree("app: lib\n\tcp lib app\nlib: src\n\tcp src lib\n"
                      "stamp: | lib\n\ttouch stamp\n",
                      lib="old", app="old", stamp="current", src="new")
            p = self.build(mode, "-n", "app", "stamp")
            self.assertIn("cp src lib", p.stdout)
            self.assertIn("cp lib app", p.stdout)
            self.assertNotIn("touch stamp", p.stdout)
            self.assertEqual((self.cwd / "lib").read_text(), "old")

    def test_12_managed_status(self):
        for code in (1, 2, 42, 127):
            self.tree(f"all:\n\texit {code}\n")
            p = self.build(MANAGED, "all", status=2)
            self.assertIn(str(code), p.stdout + p.stderr)

    def test_13_ordering_only(self):
        for mode in ENGINES:
            for header in ("all: setup .WAIT app", ".NOTPARALLEL: all\nall: setup app"):
                with self.subTest(mode=mode, header=header):
                    self.tree(header + "\n.PHONY: setup\nsetup:\n\ttouch ready\n"
                              "app: src\n\ttest -f ready\n\techo run >> log\n\tcp src app\n",
                              src="ok")
                    for _ in range(3):
                        self.build(mode, "all")
                    self.assertEqual((self.cwd / "log").read_text(), "run\n")
                    self.assertFalse(list(self.cwd.glob(".kati_wait_*")))

    def test_14_implicit_rules(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree(None, **{"main.c": "int main(void){return 0;}\n"})
                self.build(mode, "main")
                self.invoke("./main")
                self.tree("main: main.o\n\tclang++ main.o -o main\n",
                          **{"main.cpp": "int main(){return 0;}\n"})
                self.build(mode, "main")
                self.invoke("./main")
                self.tree("lib.a: lib.a(one.o) lib.a(two.o)\n",
                          **{"one.o": "1", "two.o": "2"})
                self.build(mode, "lib.a")
                self.assertEqual(self.invoke("ar", "t", "lib.a").stdout.split(),
                                 ["one.o", "two.o"])

    def test_15_distribution_inputs(self):
        for mode in (MANAGED, EXPORT):
            self.tree("am__configure_deps = configure.ac\n"
                      "all check install: aclocal.m4 lookup.h config.status\n"
                      "config.status: configure\n\tfalse\n"
                      "aclocal.m4: $(am__configure_deps)\n\tfalse\n"
                      "lookup.h: lookup.gperf\n\tfalse\n",
                      **{"configure.ac": "ac", "lookup.gperf": "src",
                         "aclocal.m4": "shipped", "lookup.h": "shipped",
                         "configure": "shipped", "config.status": "configured"})
            self.build(mode, "all")
            self.build(mode, "check")
            self.build(mode, "DESTDIR=stage", "install")
            (self.cwd / "lookup.gperf").touch()
            if mode == EXPORT:
                self.invoke("sh", "graph/ninja.sh", status=1)
            else:
                self.build(mode, "all", status=2)

    def test_16_inspect_current_include_and_subdir(self):
        for mode in (DIRECT, MANAGED):
            with self.subTest(mode=mode):
                self.tree("-include VERSION\nVERSION: FORCE\n\t@touch ran\nFORCE:\n"
                          "app.o: app.c\n\tclang -c app.c -o app.o\n",
                          VERSION="NAME=abc\n", **{"app.c": "int i;"})
                for flags in (("--why", "--json"), ("--check-deps", "--json"),
                              ("--compdb=-",)):
                    # No compiler evidence exists yet. The dependency report
                    # should return its normal "unknown" status and JSON.
                    p = self.build(mode, *flags, "app.o",
                                   status=2 if "--check-deps" in flags else 0)
                    self.assertIn("VERSION", p.stderr)
                    self.assertIn(flags[0].split("=")[0], p.stderr)
                    self.assertTrue(json.loads(p.stdout))
                    self.assertFalse((self.cwd / "ran").exists())
                self.tree("all:\n\t@cd src && $(MAKE) $@\n",
                          **{"src/Makefile": "all:\n\tclang -c main.c -o main.o\n"})
                p = self.build(mode, "--compdb=-", "--compdb-recursive", "all")
                self.assertEqual(json.loads(p.stdout)[0]["file"], "main.c")

    def test_16_quiet_compile_and_automake(self):
        self.tree("all: git.o src/hello.o\n"
                  "git.o:\n\t@echo '   ' CC git.o;clang -o git.o -c "
                  '-DNAME="\\"git\\"" git.c\n'
                  "src/hello.o:\n"
                  "\t@depbase=`echo src/hello.o | sed 's|[^/]*$$|.deps/&|;s|\\.o$$||'`;\\\n"
                  "\tclang -MD -MF $$depbase.Tpo -c -o src/hello.o src/hello.c &&\\\n"
                  "\tmv -f $$depbase.Tpo $$depbase.Po\n")
        p = self.build(DIRECT, "--compdb=-", "all")
        actions = {row["file"]: row["arguments"] for row in json.loads(p.stdout)}
        self.assertIn('-DNAME="git"', actions["git.c"])
        self.assertIn("src/.deps/hello.Tpo", actions["src/hello.c"])
        self.assertFalse((self.cwd / "git.o").exists())

    def test_17_staging_exports(self):
        for mode in (MANAGED, EXPORT):
            for option in ("PREFIX", "DESTDIR", "prefix"):
                with self.subTest(mode=mode, option=option):
                    self.tree("all install: a.o b.o\n%.o: %.c\n\tclang -c $< -o $@\n"
                              "flags.o: a.c\n\tclang -I$(" + option + ")/include -c $< -o $@\n"
                              "wrapper: b.c\n\tsh -c 'echo $$" + option + " > wrapper'\n",
                              **{"a.c": "int a;", "b.c": "int b;"})
                    def stamp(name):
                        return (self.cwd / name).stat().st_mtime_ns
                    self.build(mode, "all", "flags.o", "wrapper")
                    before = stamp("b.o")
                    flags = stamp("flags.o")
                    self.build(mode, option + "=stage", "install", "flags.o", "wrapper")
                    self.assertEqual(before, stamp("b.o"))
                    self.assertNotEqual(flags, stamp("flags.o"))
                    self.assertEqual((self.cwd / "wrapper").read_text(), "stage\n")
                    (self.cwd / "a.c").touch()
                    self.build(mode, "all")
                    self.assertEqual(before, stamp("b.o"))

    def test_17_local_driver_wrapper(self):
        self.tree("a.o: a.c\n\t./clang -c a.c -o a.o\n",
                  clang="#!/bin/sh\necho \"$DESTDIR\" > seen\nexec clang \"$@\"\n",
                  **{"a.c": "int a;"})
        (self.cwd / "clang").chmod(0o755)
        self.build(MANAGED, "a.o")
        self.build(MANAGED, "DESTDIR=stage", "a.o")
        self.assertEqual((self.cwd / "seen").read_text(), "stage\n")

    def test_17_exported_path_wrapper(self):
        for mode in (DIRECT, MANAGED, EXPORT):
            with self.subTest(mode=mode):
                self.tree("export PATH := $(CURDIR)/tools:$(PATH)\n"
                          "a.o: a.c\n\tclang -c a.c -o a.o\n",
                          **{"a.c": "int a;",
                             "tools/clang": "#!/bin/sh\n"
                             'echo "$DESTDIR $PREFIX $prefix" > seen\n'
                             'PATH="${PATH#*:}" exec clang "$@"\n'})
                (self.cwd / "tools/clang").chmod(0o755)
                for value in ("stage", "other"):
                    args = ("DESTDIR=" + value, "PREFIX=top", "prefix=sub", "a.o")
                    if mode == EXPORT:
                        self.invoke(BINARY, *mode, *args)
                        self.invoke("ninja", "-f", "graph/build.ninja")
                    else:
                        self.build(mode, *args)
                    self.assertEqual((self.cwd / "seen").read_text(), value + " top sub\n")

    def test_17_archive_path_wrappers(self):
        for mode in (MANAGED, EXPORT):
            for tool in ("ar", "ranlib"):
                for inputs in ("$(wildcard *.o)", "a.o"):
                    with self.subTest(mode=mode, tool=tool, inputs=inputs):
                        wrapper = "tools/" + tool
                        self.tree("export PATH := $(CURDIR)/tools:$(PATH)\n"
                                  "lib.a: a.o\n\trm -f $@\n\tar rc $@ " + inputs +
                                  "\n\tranlib $@\n",
                                  **{"a.o": "member", wrapper: "#!/bin/sh\n"
                                     'echo "$DESTDIR $PREFIX $prefix" > seen\n'
                                     'PATH="${PATH#*:}" exec ' + tool + ' "$@"\n'})
                        (self.cwd / wrapper).chmod(0o755)
                        for value in ("stage", "other"):
                            self.build(mode, "DESTDIR=" + value, "PREFIX=top",
                                       "prefix=sub", "lib.a")
                            self.assertEqual((self.cwd / "seen").read_text(),
                                             value + " top sub\n")

    def test_17_archive_staging(self):
        self.tree("all install: lib.a static.a\n"
                  "lib.a: a.o\n\trm -f $@\n\tar rc $@ $(wildcard *.o)\n\tranlib $@\n"
                  "static.a: a.o\n\tar rc $@ a.o\n"
                  "\t-@ (ranlib $@ || true) >/dev/null 2>&1\n", **{"a.o": "member"})
        def stamps():
            return [(self.cwd / name).stat().st_mtime_ns for name in ("lib.a", "static.a")]
        self.build(MANAGED, "all")
        before = stamps()
        self.build(MANAGED, "install", "DESTDIR=stage")
        self.assertEqual(stamps(), before)
        self.build(MANAGED, "all")
        self.assertEqual(stamps(), before)
        (self.cwd / "a.o").write_text("updated")
        self.build(MANAGED, "all")
        self.assertTrue(all(a != b for a, b in zip(stamps(), before)))
        (self.cwd / "b.o").write_text("second")
        self.build(MANAGED, "DESTDIR=other", "install")
        self.assertIn("b.o", self.invoke("ar", "t", "lib.a").stdout.split())

    def test_17_staging_header_script(self):
        self.tree("all install: version.o\n"
                  "version.o: version.c config.h\n\tclang -c version.c -o version.o\n"
                  "config.h: version.sh\n\tsh version.sh > config.tmp && mv config.tmp config.h\n",
                  **{"version.c": '#include "config.h"\nint x=VERSION;',
                     "version.sh": 'echo "#define VERSION ${VALUE:-1}"\n'})
        self.build(MANAGED, "all")
        obj = self.cwd / "version.o"
        before = obj.stat().st_mtime_ns
        self.build(MANAGED, "DESTDIR=stage", "install")
        self.build(MANAGED, "all")
        self.assertEqual(before, obj.stat().st_mtime_ns)
        self.build(MANAGED, "DESTDIR=other", "VALUE=2", "install")
        self.assertNotEqual(before, obj.stat().st_mtime_ns)

    def test_18_packed_workspace(self):
        for compression in ("xz", "zstd"):
            with self.subTest(compression=compression):
                self.tree(None, **{
                    "source/Makefile": "all check: a.o b.o\n%.o: %.c\n\tclang -c $< -o $@\n",
                    "source/a.c": "int a;", "source/b.c": '#include "b.h"\nint b=VALUE;',
                    "source/b.h": "#define VALUE 1\n"})
                adapter = self.cwd / "libexec/openmktr/omktr-portage"
                adapter.parent.mkdir(parents=True)
                shutil.copy2(ROOT / "packaging/gentoo/omktr-portage", adapter)
                adapter.chmod(0o755)
                (self.cwd / "bin").mkdir()
                (self.cwd / "bin/omktr").symlink_to(BINARY)
                def workspace(action, *args):
                    return self.invoke(BINARY, "--workspace", action, "--name", "pkg",
                                       "--root", "cache", *args).stdout.strip()
                def phase(name, goal):
                    workspace("run", "--source", "source", "--", "env",
                              "OMKTR_PORTAGE_MODE=ninja", "EBUILD_PHASE=" + name,
                              str(adapter), "-j4", goal)
                phase("compile", "all")
                build = Path(workspace("path"))
                obj = build / "b.o"
                stamp = obj.stat().st_mtime_ns
                contents = obj.read_bytes()
                workspace("pack", "--compression", compression)
                workspace("unpack")
                (self.cwd / "source/a.c").write_text("int a=2;")
                phase("compile", "all")
                phase("test", "check")
                self.assertEqual(stamp, obj.stat().st_mtime_ns)
                self.assertEqual(contents, obj.read_bytes())
                obj.write_bytes(b"X" * len(contents))
                os.utime(obj, ns=(stamp, stamp))
                phase("test", "check")
                self.assertEqual(contents, obj.read_bytes())
                (self.cwd / "source/b.h").write_text("#define VALUE 2\n")
                phase("test", "check")
                self.assertNotEqual(contents, obj.read_bytes())

    def test_19_preview_destination(self):
        for mode in (MANAGED, EXPORT):
            self.tree("install: stage/usr/bin/app\nstage/usr/bin/app:\n"
                      "\tmkdir -p stage/usr/bin\n\ttouch $@\n")
            if mode == EXPORT:
                self.invoke(BINARY, *mode, "install")
                self.invoke("sh", "graph/ninja.sh", "-n", "install")
            else:
                self.build(mode, "-n", "install")
            self.assertFalse((self.cwd / "stage").exists())
            self.build(mode, "install")
            self.assertTrue((self.cwd / "stage/usr/bin/app").is_file())

    def test_20_leaf_goals(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: src\n\tcp src all\n", src="ok")
                self.build(mode, "src")
                self.build(mode, "src", "all")
                self.assertEqual((self.cwd / "all").read_text(), "ok")
                (self.cwd / "src").unlink()
                if mode == EXPORT:
                    self.invoke("sh", "graph/ninja.sh", status=1)
                else:
                    self.build(mode, "src", status=2)

    def test_21_recursive_touch(self):
        self.tree(".PHONY: all\nall:\n\t$(MAKE) -f child sub\n"
                  "\t+@echo forced > forced\n\t@touch skipped\n",
                  child="sub:\n\techo ran > sub\n")
        self.build(DIRECT, "-t", "all")
        self.assertEqual((self.cwd / "sub").read_text(), "")
        self.assertTrue((self.cwd / "forced").exists())
        self.assertFalse((self.cwd / "skipped").exists())

    def test_21_touch_skips_ordinary_expansion(self):
        for flags in ("-t", "-nt"):
            with self.subTest(flags=flags):
                self.tree("app:\n\t@echo $(shell touch shell-ran)\n"
                          "\t$(file >file-ran,wrong)\n\t$(error skipped recipe)\n"
                          "\t@+echo $(WORD) > forced\n")
                self.build(DIRECT, flags, "WORD=yes", "app")
                self.assertEqual((self.cwd / "app").exists(), flags == "-t")
                self.assertEqual((self.cwd / "forced").read_text(), "yes\n")
                for name in ("file-ran", "shell-ran"):
                    self.assertFalse((self.cwd / name).exists())
        self.tree(".ONESHELL:\napp:\n\techo skipped\n\t$(error skipped script)\n"
                  "run:\n\t+echo $(WORD) > ran\n\techo second >> ran\n")
        self.build(DIRECT, "-t", "WORD=first", "app", "run")
        self.assertTrue((self.cwd / "app").is_file())
        self.assertEqual((self.cwd / "ran").read_text(), "first\nsecond\n")

    def test_command_line_and_computed_target_variables(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("a%: FLAGS=foo\n%b: FLAGS ?=fallback\n%b: FLAGS += bar\n"
                          "ab: DESTDIR=project\nab: CFLAGS += -DLOCAL\nab: ARCH=arm\n"
                          "ab: BIN_$(ARCH)=cross\nab: override OPT=release\n"
                          "ab:\n\t@echo '$(origin DESTDIR):$(DESTDIR):$(CFLAGS):"
                          "$(BIN_arm):$(OPT):$(FLAGS)' > result\n")
                self.build(mode, "CFLAGS=-g", "DESTDIR=stage", "OPT=debug", "ab")
                self.assertEqual((self.cwd / "result").read_text(),
                                 "command line:stage:-g:cross:release:foo bar\n")

    def test_explicit_and_bootstrap_makeflags(self):
        for flags, origin in (([], "file"), (["MAKEFLAGS=-s"], "command line")):
            with self.subTest(flags=flags):
                self.tree("all: MAKEFLAGS := -j2\nall:\n"
                          "\t@echo '$(origin MAKEFLAGS)' > out\n")
                self.build(DIRECT, *flags, "all")
                self.assertEqual((self.cwd / "out").read_text(), origin + "\n")

    def test_grouped_intermediate_ownership_by_path(self):
        for mode in ENGINES:
            for existing in ("a", "b", None):
                with self.subTest(mode=mode, existing=existing):
                    files = {existing: "old"} if existing else {}
                    self.tree(".INTERMEDIATE: a b\nall: a\na b &: src\n"
                              "\tcp src a; cp src b\n", **files, src="new")
                    self.build(mode, "all")
                    for name in ("a", "b"):
                        path = self.cwd / name
                        if name == existing:
                            self.assertEqual(path.read_text(), "new")
                        else:
                            self.assertFalse(path.exists())

    def test_recursive_group_rechecks_the_peer_after_locking(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all:\n\t$(MAKE) -f child a\n",
                          child="a b &: src\n\tcp src a; cp src b; echo run >> log\n",
                          b="old", src="new", a="new")
                self.build(mode, "all")
                self.assertEqual((self.cwd / "b").read_text(), "new")
                (self.cwd / "b").unlink()
                for _ in range(2):
                    self.build(mode, "all")
                self.assertEqual((self.cwd / "b").read_text(), "new")
                self.assertEqual((self.cwd / "log").read_text(), "run\nrun\n")

    def test_wait_subtree_duplicate_and_clean_rebuild(self):
        for mode in ENGINES:
            for header in ("all: prep .WAIT app prep", ".NOTPARALLEL: all\nall: prep app"):
                with self.subTest(mode=mode, header=header):
                    self.tree(header + "\n.PHONY: prep\nprep:\n"
                              "\trm -f obj app; sleep .05; echo new > ready\n"
                              "app: obj\n\tcp obj app\nobj: src\n\tcp ready obj\n",
                              src="src", obj="old", app="old")
                    for _ in range(2):
                        self.build(mode, "all")
                        self.assertEqual((self.cwd / "app").read_text(), "new\n")
                        (self.cwd / "ready").unlink()

    def test_wait_keep_going_preserves_real_dependencies(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: a .WAIT b\n\ttouch wrong\na: fail\n\ttouch a\n"
                          "fail:\n\tfalse\nb:\n\ttouch b\n")
                if mode == EXPORT:
                    self.invoke(BINARY, *mode, "-k", "all")
                    self.invoke("sh", "graph/ninja.sh", "-j4", status=1)
                else:
                    self.build(mode, "-k", "all", status=2)
                self.assertTrue((self.cwd / "b").exists())
                for name in ("a", "wrong"):
                    self.assertFalse((self.cwd / name).exists())

    def test_newer_inputs_group_age_and_ignored_input(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: a b\na b &: src\n"
                          "\tfor i in $?; do cp $$i a; cp $$i b; done\n",
                          b="old", src="new", a="new")
                self.build(mode, "all")
                self.assertEqual((self.cwd / "b").read_text(), "new")
                self.tree("all: out\nout: src extra\n\techo $? > out\n",
                          out="old", src="src", extra="extra")
                self.build(mode, "-o", "src", "all")
                self.assertEqual((self.cwd / "out").read_text(), "extra\n")

    def test_restart_one_nanosecond_and_optional_phony(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("include cfg.mk\ncfg.mk: input\n\tcp -p input cfg.mk\n"
                          "all:\n\techo $(X) > result\n", input="X=new\n",
                          **{"cfg.mk": "X=old\n"})
                t = 1700000000000000000
                for i, name in enumerate(("cfg.mk", "input")):
                    os.utime(self.cwd / name, ns=(t+i, t+i))
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text(), "new\n")
                for optional in (False, True):
                    self.tree(("-" if optional else "") + "include cfg.mk\n.PHONY: cfg.mk\n"
                              "cfg.mk:\n\techo NAME=ok > cfg.mk\nall:\n\ttouch result\n")
                    self.build(mode, "all", status=0 if optional else (1 if mode == EXPORT else 2))
                    self.assertEqual((self.cwd / "result").exists(), optional)
                    self.assertFalse((self.cwd / "cfg.mk").exists())

    def test_vpath_cannot_declare_phony_makefile_during_remake(self):
        for mode in ENGINES:
            for optional in ("", "-include missing.mk\n"):
                with self.subTest(mode=mode, optional=optional):
                    # Bound the restart even if the phony guard regresses.
                    self.tree("ifndef MAKE_RESTARTS\ninclude cfg.mk\nendif\n"
                              + optional + "VPATH = $(eval .PHONY: cfg.mk)\n"
                              "cfg.mk: input\n\t@cp $< $@\nall: ; @touch built\n",
                              **{"cfg.mk": "X=old\n", "input": "X=new\n"})
                    p = self.build(mode, "all", status=1 if mode == EXPORT else 2)
                    self.assertIn("prerequisites cannot be defined", p.stderr)
                    self.assertEqual((self.cwd / "cfg.mk").read_text(), "X=old\n")
                    self.assertFalse((self.cwd / "built").exists())

    def test_implicit_link_and_pattern_peer_dependencies(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("app: extra.o\n", **{
                    "app.c": "extern int other(void); int main(void){return other();}\n",
                    "extra.c": "int other(void){return 0;}\n"})
                self.build(mode, "CC=clang", "app")
                self.invoke("./app")
                self.tree("all: data.c data.h\ndata.h: meta\nmeta:\n\techo ok > meta\n"
                          "%.c %.h: %.spec\n\tcp meta data.c; cp data.c data.h\n",
                          **{"data.spec": "input"})
                self.build(mode, "all")
                self.assertEqual((self.cwd / "data.c").read_text(), "ok\n")

    def test_builtin_link_source_probes(self):
        for mode in ENGINES:
            for suffix in ("c", "cc", "cpp", "C", "f", "F", "r"):
                with self.subTest(mode=mode, suffix=suffix):
                    source = "app." + suffix
                    self.tree(f"LINK.{suffix} = cp $< $@; :\nall: app\n",
                              **{source: "payload"})
                    self.build(mode)
                    self.assertEqual((self.cwd / "app").read_text(), "payload")
            with self.subTest(mode=mode, generated=True):
                self.tree("LINK.c = cp $< $@; :\nall: app\n"
                          "app.c: ; @echo generated > $@\n", **{"app.cpp": "wrong"})
                self.build(mode)
                self.assertEqual((self.cwd / "app").read_text(), "generated\n")

    def test_cache_rechecks_missing_link_sources(self):
        # Visit enough inputs to exercise the batched directory search.
        self.tree("all: one two three four five result\nresult: app\n\t@cp $< $@\n"
                  "FC = sh link.sh\n", app="old\n", one="", two="", three="",
                  four="", five="", **{"link.sh": "cp app.f app\n"})
        self.build(DIRECT, "--profile")
        self.assertIn("Validated graph reused", self.build(DIRECT, "--profile").stderr)
        (self.cwd / "app.f").write_text("new\n")
        self.assertNotIn("Validated graph reused", self.build(DIRECT, "--profile").stderr)
        self.assertEqual((self.cwd / "result").read_text(), "new\n")
        (self.cwd / "result").unlink()
        self.build(DIRECT, "--profile")
        self.assertEqual((self.cwd / "result").read_text(), "new\n")

    def test_exported_timestamp_check_runs_in_recipe_helper(self):
        self.tree("output: in\\ file\n\t@cat 'in file' > output\n",
                  **{"in file": "before", "output": "existing"})
        output = self.cwd / "output"
        self.build(EXPORT, "--adopt-current")
        self.assertEqual(output.read_text(), "existing")
        command = self.invoke("ninja", "-f", "graph/build.ninja", "-t",
                              "commands", "output").stdout
        args = shlex.split(command)
        self.assertEqual(args[-5:], ["--internal-low-resolution-up-to-date",
                                    "output", "1", "0", "in file"])
        (self.cwd / "in file").write_text("changed")
        self.invoke("ninja", "-f", "graph/build.ninja", "output")
        self.assertEqual(output.read_text(), "changed")
        output.unlink()
        self.invoke("sh", "graph/ninja.sh", "-j4")
        self.assertEqual(output.read_text(), "changed")
        (self.cwd / "Makefile").write_text(
            "output: in\\ file\n\t@echo replacement > output\n")
        self.build(EXPORT, "--adopt-current")
        self.assertEqual(output.read_text(), "replacement\n")

    def test_managed_literal_include_reuse_and_fallback(self):
        self.tree("VALUE = default\n-include optional.mk\n"
                  ".PHONY: all\nall: ; @echo $(VALUE) > result\n")
        optional = self.cwd / "optional.mk"
        for content, expected in ((None, "default"), ("VALUE = set\n", "set"),
                                  ("VALUE := $(shell echo ran >> calls; echo shell)\n",
                                   "shell"), (None, "default")):
            if content is not None:
                optional.write_text(content)
            elif optional.exists():
                optional.unlink()
            for _ in range(2):
                self.build(MANAGED)
                self.assertEqual((self.cwd / "result").read_text(), expected + "\n")
        self.assertEqual((self.cwd / "calls").read_text(), "ran\nran\n")

    def test_dangling_link_source_becomes_available(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: result\nresult: sub/app\n\t@cp $< $@\n"
                          "LINK.c = cp $< $@; :\n", **{"sub/app": "old"})
                (self.cwd / "sub/app.c").symlink_to("../payload")
                self.build(mode)
                self.assertEqual((self.cwd / "result").read_text(), "old")
                # The list of names under sub/ stays identical.
                (self.cwd / "payload").write_text("new")
                self.build(mode)
                self.assertEqual((self.cwd / "result").read_text(), "new")

    def test_single_link_search_tracks_only_literal_candidates(self):
        for mode in (MANAGED, EXPORT):
            with self.subTest(mode=mode):
                self.tree(".PHONY: all\nall: app\nLINK.f = cp $< $@; :\n", app="old")
                self.build(mode)
                graph = "graph" if mode == EXPORT else ".openmktr/ninja"
                published = self.cwd / graph / "build.ninja"
                original = published.resolve()
                (self.cwd / "unrelated.c").write_text("other")
                self.build(mode)
                self.assertEqual(published.resolve(), original)
                (self.cwd / "app.f").write_text("new")
                self.build(mode)
                self.assertEqual((self.cwd / "app").read_text(), "new")

    def test_ninja_rechecks_missing_link_sources(self):
        for mode in (MANAGED, EXPORT):
            for target, suffix in (("app", "f"), ("sub/app", "cpp"),
                                   (".app", "C")):
                with self.subTest(mode=mode, target=target):
                    self.tree(f"all: result\nresult: {target}\n\t@cp $< $@\n"
                              f"LINK.{suffix} = cp $< $@; :\n", **{target: "old"})
                    self.build(mode)
                    result = self.cwd / "result"
                    self.assertEqual(result.read_text(), "old")
                    stamp = result.stat().st_mtime_ns
                    self.build(mode)
                    self.assertEqual(result.stat().st_mtime_ns, stamp)
                    (self.cwd / f"{target}.{suffix}").write_text("new")
                    self.build(mode)
                    self.assertEqual(result.read_text(), "new")

    def test_compiler_after_multiline_message_still_tracks_headers(self):
        self.tree("define MESSAGE :=\nbuilding\nclang -c unit.c -o unit.o\nendef\n"
                  "unit.o: unit.c\n\t@echo $(MESSAGE)\n",
                  **{"unit.c": '#include "local.h"\nint value = N;\n',
                     "local.h": "#define N 1\n"})
        self.build(DIRECT)
        output = self.cwd / "unit.o"
        before = output.read_bytes()
        self.assertNotIn("building", self.build(DIRECT).stdout)
        (self.cwd / "local.h").write_text("#define N 2\n")
        self.assertIn("building", self.build(DIRECT).stdout)
        self.assertNotEqual(output.read_bytes(), before)

    def test_literal_checkout_and_goals(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree(None)
                self.cwd = self.cwd / "repo #cost$x"
                self.cwd.mkdir()
                (self.cwd / "Makefile").write_text(
                    "all:\n\tprintf '%s' '$(CURDIR):$(MAKECMDGOALS)' > out\nfoo$$x: ;\n")
                self.build(mode, "all", "foo$x")
                self.assertEqual((self.cwd / "out").read_text(), str(self.cwd) + ":all foo$x")

    def test_secondary_stem_and_generated_vpath(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree(".SECONDEXPANSION:\nall: image.bin\n"
                          "image.%: $$(%_DATA) $$(%_CODE) fixed\n\techo $^ > result\n"
                          "image.bin: bin_DATA := data\n%.bin: bin_CODE := code\n"
                          "fixed data code:\n\techo made > $@\n")
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text(), "data code fixed\n")
                self.tree("VPATH=generated\nall: config.inc\n\tcat $< > result\n"
                          "%.inc:\n\techo wrong > $@\ngenerated/config.inc:\n\techo ok > $@\n",
                          **{"generated/marker": ""})
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text(), "ok\n")
                self.assertFalse((self.cwd / "config.inc").exists())

    def test_deferred_pattern_functions_and_literal_dollars(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree(".SECONDEXPANSION:\nall: dir/bar.o\n"
                          "%.o: $$(addsuffix /%.c,foo bar) foo.h\n\techo $^ > result\n",
                          **{"dir/foo/bar.c": "", "dir/bar/bar.c": "", "foo.h": ""})
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text(),
                                 "dir/foo/bar.c dir/bar/bar.c foo.h\n")
                self.tree("all: $$(PRE)\n.DEFAULT:\n\techo '$@' > result\n")
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text(),
                                 "$\n" if mode == DIRECT else "$(PRE)\n")

    def test_release_config_templates_respect_freshness(self):
        for name in ("config.hin", "config_h.in"):
            with self.subTest(name=name):
                self.tree("am__configure_deps = configure.ac\n"
                          f"all: {name}\n{name}: configure.ac\n\techo refreshed > $@\n",
                          **{"configure.ac": "src", name: "shipped"})
                self.build(MANAGED, "all")
                self.assertEqual((self.cwd / name).read_text(), "shipped")
                (self.cwd / "configure.ac").touch()
                self.build(MANAGED, "all")
                self.assertEqual((self.cwd / name).read_text(), "refreshed\n")

    def test_staging_generated_source_and_quiet_archive(self):
        self.tree("all: lib.a\nlib.a: src.o\n\trm -f $@\n"
                  '\t@printf "AR\\t%s\\n" $@; ar rcD $@ $^\n\tranlib $@\n'
                  "src.o: src.c\n"
                  '\t@printf "CC\\t%s\\n" $@; clang $(CFLAGS) -c -o $@ $<\n'
                  'src.c: spec\n\tprintf "int x = %s;\\n" "$$(cat spec)" > src.c\n',
                  spec="1")
        def stamps():
            return [(self.cwd / name).stat().st_mtime_ns
                    for name in ("src.c", "src.o", "lib.a")]
        self.build(MANAGED, "all")
        first = stamps()
        self.build(MANAGED, "DESTDIR=stage", "all")
        self.assertEqual(stamps(), first)
        self.build(MANAGED, "DESTDIR=stage", "CFLAGS=-g", "all")
        self.assertNotEqual(stamps()[1:], first[1:])
        (self.cwd / "spec").write_text("2")
        self.build(MANAGED, "DESTDIR=stage", "CFLAGS=-g", "all")
        self.assertIn("2", (self.cwd / "src.c").read_text())

    def test_why_and_preview_are_read_only(self):
        self.tree("all: stage/bin/out\nstage/bin/out: input\n"
                  "\tmkdir -p stage/bin; cp $< $@\n", input="ok")
        self.build(MANAGED, "all")
        shutil.rmtree(self.cwd / "stage")
        self.build(MANAGED, "--why", "--json", "all")
        self.assertFalse((self.cwd / "stage").exists())
        self.tree("all: main.o\nmain.o: main.c\n\tclang $(CFLAGS) -c main.c -o main.o\n",
                  **{"main.c": '#include "header.h"\nint x;\n', "header.h": ""})
        self.build(MANAGED, "all")
        self.assertNotIn("-c main.c", self.build(MANAGED, "-n", "all").stdout)
        self.assertIn("clang -O2", self.build(MANAGED, "-n", "CFLAGS=-O2", "all").stdout)
        (self.cwd / "header.h").touch()
        self.assertIn("-c main.c", self.build(MANAGED, "-n", "all").stdout)
        (self.cwd / "main.c").touch()
        self.assertIn("-c main.c", self.build(MANAGED, "-n", "all").stdout)

    def test_make_functions_and_indirect_export(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("REV = $(shell echo abc)\nexport VERSION = $(REV)\nX=file\n"
                          "all:\n\techo $(REV):$$VERSION > result\n"
                          "\tprintf '%s\\n' '$(call notdir,dir/foo.c dir/bar.c)' "
                          "'$(call origin,X)' '$(foreach item ,apple pear,[$(item)])' "
                          "'$(word 1  ,hello world)/$(word 4294967297,one two)' "
                          "'$(suffix obj.v1/app src/test.c)' "
                          "'$(filter foo\\%bar,foo%bar fooXbar)' "
                          "'$(intcmp 3,3):$(intcmp 4,3,lt,ge)' "
                          "'$(let x y,foo bar    baz  ,[$(y)])' >> result\n")
                self.build(mode, "all")
                self.assertEqual((self.cwd / "result").read_text().splitlines(),
                                 ["abc:abc", "foo.c bar.c", "file", "[apple] [pear]",
                                  "hello/", ".c", "foo%bar", "3:ge", "[bar    baz  ]"])

    def test_signed_and_out_of_range_word_indices(self):
        self.tree("all:\n\t@echo '$(word $(N),one two)' > word\n")
        for index, value in (("+1", "one"), ("9223372036854775807", "")):
            self.build(DIRECT, "N=" + index, "all")
            self.assertEqual((self.cwd / "word").read_text(), value + "\n")
        self.build(DIRECT, "N=9223372036854775808", "all", status=2)

    def test_wildcard_target_default_and_late_rule(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: a.one a.two copy\n.PHONY: a.one a.two\na.*:\n"
                          "\techo built > $@\n.DEFAULT:\n\tcp originals/$< $@\n",
                          **{"a.one": "old", "a.two": "old", "originals/copy": "new"})
                self.build(mode, "all")
                for name in ("a.one", "a.two"):
                    self.assertEqual((self.cwd / name).read_text(), "built\n")
                self.assertEqual((self.cwd / "copy").read_text(), "new")
                self.tree("all:\n\t$(eval all: extra)\n\ttouch wrong\nextra:\n\ttouch extra\n")
                if mode == EXPORT:
                    # Either conversion or deferred recipe expansion can reject the rule.
                    p = subprocess.run([BINARY, *mode, "all"], cwd=self.cwd,
                                       capture_output=True, text=True, timeout=45)
                    if not p.returncode:
                        p = self.invoke("sh", "graph/ninja.sh", status=1)
                    self.assertIn("prerequisites", p.stdout + p.stderr)
                else:
                    self.build(mode, "all", status=2)
                self.assertFalse((self.cwd / "wrong").exists())

    def test_archives_automatic_variables_and_member_list(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree('lib.a(a.o): a.o\n\t@echo "$@/$%/$</$*" > out\n\tar rcs "$@" $<\n',
                          **{"a.o": "one"})
                self.build(mode, "lib.a(a.o)")
                self.assertEqual((self.cwd / "out").read_text(), "lib.a/a.o/a.o/a\n")
                self.assertTrue((self.cwd / "lib.a").is_file())
                self.tree("lib.a: lib.a(a.o b.o)\n", **{"a.o": "one", "b.o": "two"})
                self.invoke(BINARY, *mode, "-j1", "lib.a")
                if mode == EXPORT:
                    self.invoke("sh", "graph/ninja.sh", "-j1")
                self.assertEqual(self.invoke("ar", "t", "lib.a").stdout.splitlines(),
                                 ["a.o", "b.o"])

    def test_archive_wildcards_member_timestamps_and_long_names(self):
        long = "member-beyond-the-short-name-field.o"
        self.tree(f"all: lib( a.o  {long} )\n", **{"a.o": "first", long: "second"})
        first = self.invoke(BINARY, "-j1", "ARFLAGS=rcU")
        self.assertEqual(first.stdout.splitlines(), ["ar rcU lib a.o", f"ar rcU lib {long}"])
        (self.cwd / "Makefile").write_text("all: lib( *.o )\n\t@echo '$^' > inputs\n")
        self.invoke(BINARY, "-j4", "-q", "lib(a.o)", status=0)
        os.utime(self.cwd / "a.o", (1700000002,) * 2)
        self.invoke(BINARY, "-q", "lib(a.o)", status=1)
        result = self.build(DIRECT, "ARFLAGS=rcU")
        self.assertEqual(result.stdout.splitlines(), ["ar rcU lib a.o"])
        self.assertEqual((self.cwd / "inputs").read_text(), f"a.o {long}\n")
        self.invoke(BINARY, "-q", "lib(a.o)")
        self.invoke(BINARY, "-q", f"lib({long})")
        # -t must change the date field in the archive, never a pseudo-path.
        os.utime(self.cwd / "a.o", (1700000003,) * 2)
        self.invoke(BINARY, "-t", "lib(a.o)")
        self.assertFalse((self.cwd / "lib(a.o)").exists())
        self.invoke(BINARY, "-q", "lib(a.o)")
        self.assertEqual(self.invoke("ar", "p", "lib", long).stdout, "second")

    def test_archive_aggregation_and_user_rule_precedence(self):
        names = [f"member{i}.o" for i in range(16)]
        rule = "lib.a: lib.a(" + " ".join(names) + ")\n"
        self.tree(rule, **{name: name for name in names})
        first = self.build(DIRECT, "--werror-implicit-rules", "ARFLAGS=rc")
        self.assertEqual(first.stdout.splitlines(), ["ar rc lib.a " + " ".join(names)])
        stamp = (self.cwd / "lib.a").stat().st_mtime_ns
        self.build(DIRECT, "ARFLAGS=rc")
        self.assertEqual((self.cwd / "lib.a").stat().st_mtime_ns, stamp)
        self.tree("lib.a: lib.a(one.o)\n(%): % ; @echo '$%' > member\n",
                  **{"one.o": "one"})
        self.build(DIRECT)
        self.assertEqual((self.cwd / "member").read_text(), "one.o\n")
        self.assertFalse((self.cwd / "lib.a").exists())

    def test_parallel_archive_member_writers(self):
        names = [f"item{i}.o" for i in range(16)]
        self.tree("all: obj.a(" + " ".join(names) + ")\n"
                  "(%): %\n\t@mkdir lock && ar rcU $@ $< && rmdir lock\n",
                  **{name: name for name in names})
        self.build(DIRECT)
        self.assertCountEqual(self.invoke("ar", "t", "obj.a").stdout.splitlines(), names)
        self.build(DIRECT, "-q", *[f"obj.a({name})" for name in names])

    def test_deferred_archive_update_with_missing_intermediates(self):
        for jobs in ("-j1", "-j4"):
            with self.subTest(jobs=jobs):
                self.tree("lib.a: lib.a(a.o b.o)\n"
                          "(%): % ;\n"
                          "%.a: ; @echo '$?' >> updates && ar rcU $@ $?\n"
                          "%.o: %.c ; @cp -p $< $@\n",
                          **{"a.c": "one", "b.c": "two"})
                self.invoke(BINARY, jobs)
                self.assertFalse((self.cwd / "a.o").exists())
                self.assertFalse((self.cwd / "b.o").exists())
                self.invoke(BINARY, jobs, "-q")
                # Change the source in a different whole second from the member.
                stamp = 1700000010
                (self.cwd / "b.c").write_text("new")
                os.utime(self.cwd / "b.c", (stamp,) * 2)
                self.invoke(BINARY, jobs)
                self.assertEqual((self.cwd / "updates").read_text(), "a.o b.o\nb.o\n")
                self.assertEqual(self.invoke("ar", "p", "lib.a", "b.o").stdout, "new")

    def test_archive_vpath_and_member_pattern_stem(self):
        self.tree("vpath % dest\nall: library(name.o)\n"
                  "(%.o): %.source\n"
                  "\t@echo '$@/$%/$*/$<' >> seen\n"
                  "\t@cd dest && touch $% && ar rcU $@ $% && rm $%\n",
                  **{"name.source": "ok", "dest/empty": ""})
        for _ in range(2):
            self.build(DIRECT)
        self.assertEqual((self.cwd / "seen").read_text(), "library/name.o/name/name.source\n")

    def test_invalid_archive_and_literal_parentheses(self):
        self.tree("all: sample.a(data).txt\nsample.a(data).txt: ; @echo '$@'\n",
                  **{"bad.a": "!<arch>\ntruncated"})
        self.assertEqual(self.build(DIRECT).stdout, "sample.a(data).txt\n")
        self.invoke(BINARY, "-r", "bad.a(part)", status=2)
        self.assertEqual((self.cwd / "bad.a").read_text(), "!<arch>\ntruncated")

    def test_shell_submake_jobserver_and_recursion_level(self):
        for transport in ("pipe", "fifo"):
            with self.subTest(transport=transport):
                self.tree("ifeq ($(MAKELEVEL),0)\nall: ; @$(MAKE) child\n"
                          "else ifeq ($(MAKELEVEL),1)\n"
                          "result := $(shell $(MAKE) leaf)\n"
                          "child: ; @echo 'child $(MAKELEVEL) $(result)'\n"
                          "else\nleaf: ; @echo 'leaf $(MAKELEVEL)'\nendif\n")
                p = self.invoke(BINARY, "--no-print-directory", "-j2",
                                "--jobserver-style=" + transport)
                self.assertEqual(p.stdout, "child 1 leaf 2\n")
                self.assertEqual(p.stderr, "" if transport == "fifo" else
                                 "omktr[2]: warning: jobserver unavailable: using -j1."
                                 "  Add '+' to parent make rule.\n")

    def test_features_match_execution_mode(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: ; @echo '$(.FEATURES)' > features\n")
                features = json.loads(self.invoke(BINARY, *mode, "--features-json").stdout)
                self.build(mode)
                self.assertEqual((self.cwd / "features").read_text().split(),
                                 features["make_features"])
                for feature in ("archives", "jobserver", "jobserver-fifo"):
                    self.assertEqual(feature in features["make_features"], mode == DIRECT)

    def test_archive_lists_quoted_neighbors_and_provider_lookup(self):
        self.tree("VPATH = dest\nlib.a(one.o two.o): ; @echo '$@ $%'\n"
                  "use: some\\ file data.a(x.o y.o) | data.a(z.o)\n\t@echo '$^ | $|'\n"
                  "find: other.a(x.o) ; @echo '$<'\n%.probe: data.a(%.o) ; @echo '$<'\n"
                  "%.wild: data.a(%.o*) ; @echo '$<'\nglob: *.a(y.o) ; @echo '$<'\n",
                  **{"some file": "", "x.o": "x", "y.o": "y", "z.o": "z"})
        self.invoke("ar", "rcU", "data.a", "z.o", "y.o", "x.o")
        (self.cwd / "dest").mkdir()
        shutil.copy2(self.cwd / "data.a", self.cwd / "dest/other.a")
        for name in ("x.o", "y.o", "z.o"):
            (self.cwd / name).unlink()
        for target, expected in (("lib.a(one.o)", "lib.a one.o"),
                                 ("lib.a(two.o)", "lib.a two.o"),
                                 ("use", "some file x.o y.o | z.o"),
                                 ("find", "dest/other.a(x.o)"),
                                 ("x.probe", "data.a(x.o)"),
                                 ("x.wild", "data.a(x.o)"),
                                 ("glob", "data.a(y.o)")):
            with self.subTest(target=target):
                self.assertEqual(self.build(DIRECT, target).stdout.strip(), expected)

    def test_archive_rule_precedence_and_explicit_stems(self):
        self.tree("lib.a(s%.zz): ; @echo '$*'\nlib.a(n.unknown): ; @echo 'stem=$*'\n"
                  "(%): ; @echo member\n%: ; @echo ordinary\n")
        for goal, expected in (("lib.a(sx.zz)", "x"), ("lib.a(n.unknown)", "stem="),
                               ("lib.a(x)", "ordinary")):
            self.assertEqual(self.build(DIRECT, goal).stdout.strip(), expected)

    def test_aggregate_and_member_writers_share_archive_lock(self):
        for rule in ("lib.a: lib.a(x.o)", "lib.a: x.o ; @$(AR) $(ARFLAGS) $@ $<"):
            with self.subTest(rule=rule):
                self.tree("AR=./writer\nARFLAGS=rcU\nall: lib.a lib.a(y.o)\n" + rule + "\n",
                          **{"x.o": "x", "y.o": "y", "writer":
                             '#!/bin/sh\nset -e\nmkdir lock\nsleep .05\nar "$@"\nrmdir lock\n'})
                (self.cwd / "writer").chmod(0o755)
                self.build(DIRECT)
                self.assertCountEqual(self.invoke("ar", "t", "lib.a").stdout.splitlines(),
                                      ["x.o", "y.o"])

    def test_question_stops_and_reports_forced_errors(self):
        for first, rc in (("@echo ordinary", 1), ("+false", 1), ("+exit 42", 2)):
            with self.subTest(first=first):
                self.tree("all:\n\t" + first + "\n\t+touch unexpected\n")
                p = self.build(DIRECT, "-q", "all", status=rc)
                self.assertFalse((self.cwd / "unexpected").exists())
                if rc == 2:
                    self.assertIn("Error 42", p.stderr)
        self.tree("all:\n\t-+exit 42\n\t+touch expected\n")
        self.build(DIRECT, "-q")
        self.assertTrue((self.cwd / "expected").exists())

    def test_wait_rechecks_terminal_source(self):
        for state in ({"src": "old", "app": "old"}, {"app": "old"}):
            with self.subTest(state=state):
                self.tree("all: refresh .WAIT app\nrefresh: ; @echo new > src\n"
                          "app: src\n\t@cp src app\n", **state)
                self.build(DIRECT)
                self.assertEqual((self.cwd / "app").read_text(), "new\n")
        self.tree("all: refresh .WAIT app\nrefresh: ; @:\napp: missing ; @touch app\n")
        self.build(DIRECT, status=2)
        self.assertFalse((self.cwd / "app").exists())

    def test_path_parent_after_symlink(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: PATH := link/..\nall: ; @generate.sh\n",
                          **{"dir/sub/placeholder": "",
                             "dir/generate.sh": "#!/bin/sh\necho yes > ran\n"})
                (self.cwd / "link").symlink_to("dir/sub")
                (self.cwd / "dir/generate.sh").chmod(0o755)
                self.build(mode)
                self.assertEqual((self.cwd / "ran").read_text(), "yes\n")

    def test_compdb_automake_configuration_target_can_build_children(self):
        self.tree("am__configure_deps = configure.ac\nall: config.h\n"
                  "config.h: ; @$(MAKE) -C child\n",
                  **{"child/Makefile": "all: a.o\na.o: a.c\n\tclang -c a.c -o a.o\n",
                     "child/a.c": "int x;"})
        p = self.build(DIRECT, "--strict-coverage", "--compdb=-", "--compdb-recursive", "all")
        self.assertIn("a.c", p.stdout)
        self.assertFalse((self.cwd / "child/a.o").exists())

    def test_automake_header_guard_requires_the_declared_stamp(self):
        for directory in ("", "src/"):
            for goal, expected in (("stamp-h1", 0), ("stamp-h2", 2),
                                   ("stamp-h1 build-child", 2)):
                with self.subTest(directory=directory, goal=goal):
                    header, stamp = directory + "config.h", directory + "stamp-h1"
                    self.tree("am__configure_deps = configure.ac\n"
                              f"all: {header} app.o\n{header}: {stamp}\n"
                              f"\t@test -f $@ || $(MAKE)  {directory}{goal}\n"
                              "app.o: app.c\n\tclang -c app.c -o app.o\n",
                              **{"app.c": "int x;", stamp: ""})
                    p = self.build(DIRECT, "--strict-coverage", "--compdb=-",
                                   "--compdb-recursive", "all", status=expected)
                    self.assertIn("unresolved submake" if expected else "coverage 1/1",
                                  p.stderr)
                    self.assertFalse((self.cwd / "app.o").exists())

    def test_automake_template_guard_is_distinct_from_unknown_submake(self):
        for goal, expected in (("am--refresh", 0), ("build-child", 2),
                               ("am--refresh build-child", 2), ("am--refresh-x", 2),
                               ("am--refresh);; *) ($(MAKE) build-child", 2)):
            with self.subTest(goal=goal):
                self.tree("am__configure_deps = configure.ac\nall: Makefile.in app.o\n"
                          "Makefile.in: configure.ac\n"
                          "\t@for dep in $?; do case '$(am__configure_deps)' in "
                          "*$$dep*) (cd .. && $(MAKE) " + goal + ");; esac; done\n"
                          "app.o: app.c\n\tclang -c app.c -o app.o\n",
                          **{"app.c": "int x;", "configure.ac": ""})
                p = self.build(DIRECT, "--strict-coverage", "--compdb=-",
                               "--compdb-recursive", "all", status=expected)
                if expected:
                    self.assertIn("unresolved submake", p.stderr)
                else:
                    self.assertIn("coverage 1/1", p.stderr)
                self.assertFalse((self.cwd / "app.o").exists())

    def test_static_secondary_stem_keeps_directory(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree(".SECONDEXPANSION:\nsrc/a.o: %.o: generated/$$*.c\n"
                          "\t@echo '$@ $* $^' > out\n",
                          **{"generated/a.c": "wrong", "generated/src/a.c": "right"})
                self.build(mode, "src/a.o")
                self.assertEqual((self.cwd / "out").read_text(), "src/a.o src/a generated/src/a.c\n")

    def test_overridden_immediate_effects_and_unexport_modifiers(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("unexport = literal\nunexport override V = local\n"
                          "X := $(file >global,ok)\nall: X := $(file >target,ok)\n"
                          "all: Y != echo ok > shell\n"
                          "all: ; @echo '$(unexport) $(V) $(X) $(Y)' \"$$V\" > out\n")
                self.build(mode, "V=caller", "X=x", "Y=y")
                self.assertEqual((self.cwd / "out").read_text(), "literal local x y \n")
                for name in ("global", "target", "shell"):
                    self.assertEqual((self.cwd / name).read_text(), "ok\n")

    def test_pattern_appends_in_declaration_order_and_literal_percent(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("a%: V += A\n%b: V += B\na%: V += C\n"
                          "a%: X = first\n%b: X = second\na%: X += last\n"
                          "a\\%: L = literal\nab a\\%: ; @echo '$@/$(V)/$(X)/$(L)' > '$@.txt'\n")
                self.build(mode, "ab", "a%")
                self.assertEqual((self.cwd / "ab.txt").read_text(), "ab/A B C/second last/\n")
                self.assertIn("/literal", (self.cwd / "a%.txt").read_text())

    def test_visibility_prefix_requires_two_arguments(self):
        for call in ("$(call KATI_visibility_prefix,FOO)", "$(KATI_visibility_prefix FOO)"):
            with self.subTest(call=call):
                self.tree(call + "\nall: ; @echo ok\n")
                p = self.build(DIRECT, status=2)
                self.assertIn("insufficient", p.stderr)

    def test_cancelled_and_terminal_rules(self):
        for mode in ENGINES:
            for text, files in (
                ("%.o: %.c\nall: x.o\n", {"x.c": "int a;\n"}),
                ("all: config.z\n%.z:: %.x\n\techo ran > $@\n%.x: ;\nother: config.x\n",
                 {"config.z": "old"}),
            ):
                with self.subTest(mode=mode, text=text):
                    self.tree(text, **files)
                    if mode == EXPORT and "x.c" in files:
                        self.invoke(BINARY, *mode, "all")
                        self.invoke("sh", "graph/ninja.sh", status=1)
                    else:
                        self.build(mode, "all", status=1 if mode == EXPORT else 2)
                    for name, data in files.items():
                        self.assertEqual((self.cwd / name).read_text(), data)
                    self.assertFalse((self.cwd / "x.o").exists())

    def test_builtin_assembly_and_library_search(self):
        for mode in ENGINES:
            with self.subTest(mode=mode):
                self.tree("all: src.o -lwidget\n\techo $^ > out\n",
                          **{"src.S": ".text\n", "libwidget.a": ""})
                self.build(mode, "CC=clang", "all")
                self.assertTrue((self.cwd / "src.o").is_file())
                self.assertEqual((self.cwd / "out").read_text(), "src.o libwidget.a\n")

    def test_serial_declarations_and_forced_query(self):
        self.tree("app: | setup\napp: source\nsetup:\n\techo ready > ready\n"
                  "source:\n\tcp ready result\n")
        self.invoke(BINARY, "-j1", "app")
        self.assertEqual((self.cwd / "result").read_text(), "ready\n")
        self.tree("all:\n\t+echo ran > result\n")
        self.invoke(BINARY, "-q", "all")
        self.assertEqual((self.cwd / "result").read_text(), "ran\n")

    def test_recursive_automake_quiet_compilation_database(self):
        self.tree("am__configure_deps = configure.ac\nall: all-recursive\n"
                  "all-recursive:\n\t@target=`echo all-recursive | sed s/-recursive//`; "
                  "case all-recursive in *) list='lib' ;; esac; for subdir in $$list; do "
                  "(cd $$subdir && $(MAKE)  $$local_target); done; "
                  "$(MAKE) \"$$target-am\"; touch unsafe\n"
                  "all-am: foo.o\nfoo.o:\n"
                  '\t@printf "CC\\t%s\\n" $@; clang -c -o $@ foo.c\n',
                  **{"lib/Makefile":
                     'all: bar.o\nbar.o:\n\t@echo "  CC      " bar.o;clang -c -o bar.o '
                     "`test -f 'bar.c' || echo './'`bar.c\n"
                     "\tmv -f .deps/bar.Tpo .deps/bar.Po\n",
                     "lib/bar.c": "int bar;\n", "foo.c": "int foo;\n"})
        p = self.build(DIRECT, "--compdb=-", "--compdb-recursive", "all")
        self.assertCountEqual([row["file"] for row in json.loads(p.stdout)], ["foo.c", "bar.c"])
        self.assertFalse((self.cwd / "unsafe").exists())
        self.assertFalse((self.cwd / "foo.o").exists())

    def test_guarded_generator_inspection(self):
        for guard, expected in (
            ("{ test -f parser.c && test ! parser.c -ot grammar.y; }", 0),
            ("{ test -f parser.c && test ! other.c -ot grammar.y; }", 2),
            ("{ test -f parser.c && touch unsafe; }", 2),
            ("{ test -f $$FILE && test ! $$FILE -ot grammar.y; }", 2),
        ):
            with self.subTest(guard=guard):
                self.tree("all: parser.c\nparser.c:\n\t@" + guard +
                          " || $(MAKE) generate-parser\n"
                          "generate-parser: helper.o\n\ttouch unsafe\n"
                          "helper.o:\n\tclang -c helper.c -o helper.o\n",
                          **{"helper.c": "int helper;\n", "grammar.y": ""})
                p = self.build(DIRECT, "--compdb=-", "--compdb-recursive",
                               "--strict-coverage", "all", status=expected)
                if expected:
                    self.assertIn("unresolved submake", p.stderr)
                else:
                    self.assertIn("coverage 1/1", p.stderr)
                    self.assertEqual([r["file"] for r in json.loads(p.stdout)], ["helper.c"])
                for file in ("helper.o", "unsafe", "parser.c"):
                    self.assertFalse((self.cwd / file).exists())

    def test_interleaved_pattern_bindings(self):
        for mode in ENGINES:
            self.tree("li%: A = core\n%.o: B = release\nli%: B += debug\n"
                      "%.o: A += module\nlibx.o:\n\t@echo '$(A)/$(B)' > result\n")
            self.build(mode, "libx.o")
            self.assertEqual((self.cwd / "result").read_text(), "core module/release debug\n")

    def test_static_pattern_directory_and_literal_percent(self):
        for mode in ENGINES:
            self.tree("all: src/obj%name.o\n"
                      "src/obj\\%name.o: %.o: generated/%.c hash\\%/%.h\n"
                      "\t@echo '$@ $^' > result\n",
                      **{"generated/src/obj%name.c": "", "hash%/src/obj%name.h": ""})
            self.build(mode, "all")
            self.assertEqual((self.cwd / "result").read_text().strip(),
                             "src/obj%name.o generated/src/obj%name.c hash%/src/obj%name.h")

    def test_reject_unbuildable_deferred_pattern(self):
        for mode in ENGINES:
            for fallback in (True, False):
                with self.subTest(mode=mode, fallback=fallback):
                    self.tree(".SECONDEXPANSION:\nx_INPUT = absent\n"
                              "unit%: $$($$*_INPUT)\n\t@echo bad > result\n" +
                              ("%x: source\n\t@echo $< > result\n" if fallback else ""),
                              source="ok")
                    if fallback:
                        self.build(mode, "-r", "unitx")
                        self.assertEqual((self.cwd / "result").read_text(), "source\n")
                    else:
                        if mode == EXPORT:
                            self.invoke(BINARY, *mode, "-r", "unitx")
                            p = self.invoke("sh", "graph/ninja.sh", status=1)
                        else:
                            p = self.build(mode, "-r", "unitx", status=2)
                        self.assertIn("unitx", p.stderr)
                        self.assertNotIn("absent", p.stderr)
                        self.assertFalse((self.cwd / "result").exists())

    def test_secondary_expansion_on_grouped_peer(self):
        for mode in ENGINES:
            self.tree(".SECONDEXPANSION:\nall: left right\n"
                      "right: extra\nright_INPUT = prerequisite\n"
                      "left right &: $$($$@_INPUT)\n\tcat extra prerequisite > left; cp left right\n"
                      "extra prerequisite:\n\t@echo $@ > $@\n")
            self.build(mode, "all")
            for path in ("left", "right"):
                self.assertEqual((self.cwd / path).read_text(), "extra\nprerequisite\n")

    def test_grouped_double_colon_entries_share_only_their_own_recipe(self):
        for goal, expected in (("first", ["one"]), ("center", ["one", "two"]),
                               ("last", ["two"]), ("all", ["one", "two"])):
            self.tree(".PHONY: all first center last\nall: first center last\n"
                      "first center &:: ; @echo one >> log\n"
                      "center last &:: ; @echo two >> log\n")
            self.build(DIRECT, goal)
            self.assertCountEqual((self.cwd / "log").read_text().splitlines(), expected)

    def test_double_colon_visits_and_deferred_output(self):
        self.tree(".SECONDEXPANSION:\n"
                  "out:: a $$(info expand-a) ; @echo recipe-a\n"
                  "out:: b $$(info expand-b) ; @echo recipe-b\n"
                  "a b: ; @echo input-$@\n")
        p = self.invoke(BINARY, "-j1", "out")
        self.assertEqual(p.stdout.splitlines(),
                         ["expand-a", "input-a", "recipe-a",
                          "expand-b", "input-b", "recipe-b"])

    def test_vpath_collision_prefers_declared_provider(self):
        self.tree(".SECONDEXPANSION:\nvpath %.c src\nall: hello.c\n\t@echo $^ >> log\n"
                  "hello.c: $$(info local) ; @echo bad >> log\n"
                  "src/hello.c: $$(info provider) ; @echo $@ >> log\n")
        p = self.build(DIRECT, "all")
        self.assertIn("Makefile:5: Recipe was specified", p.stderr)
        self.assertEqual(p.stdout.splitlines(), ["provider", "local"])
        self.assertEqual((self.cwd / "log").read_text(), "src/hello.c\nsrc/hello.c\n")

    def test_inputless_pattern_keeps_existing_leaf_and_restores_missing_file(self):
        for mode in ENGINES:
            self.tree(".SUFFIXES:\n%.generated: .WAIT\n%.generated:\n"
                      "\t@printf built > $@\nall: item.generated\n",
                      **{"item.generated": "seed"})
            self.build(mode, "all")
            path = self.cwd / "item.generated"
            self.assertEqual(path.read_text(), "seed")
            path.unlink()
            self.build(mode, "all")
            self.assertEqual(path.read_text(), "built")

    def test_declared_and_temporary_pattern_peers(self):
        self.tree("all: output.c output.o\n"
                  "%.c %.h: %.in ; @touch $*.c $*.h\n"
                  "%.o: %.c %.h ; @cat $^ > $@\n", **{"output.in": ""})
        p = self.build(DIRECT, "all")
        self.assertIn("rm output.h", p.stdout)
        self.assertTrue((self.cwd / "output.c").exists())
        self.assertFalse((self.cwd / "output.h").exists())

    def test_make_diagnostic_context(self):
        cases = [
            ("all: unknown\n", "omktr: *** No rule to make target 'unknown', needed by 'all'.  Stop."),
            ("all:\n\t@exit 7\n", "omktr: *** [Makefile:2: all] Error 7"),
            ("all: PATH := .\nall: ; @missing.sh\n",
             "omktr: missing.sh: No such file or directory\nomktr: *** [Makefile:2: all] Error 127"),
            ("all: ; @echo $(word 0,a)\n",
             "Makefile:1: *** first argument to 'word' function must be greater than 0.  Stop."),
            (".SECONDEXPANSION:\nall: $$(eval $$(RULE))\nRULE = injected: input\n",
             "prerequisites cannot be defined in recipes"),
        ]
        for source, message in cases:
            with self.subTest(source=source):
                self.tree(source)
                p = self.build(DIRECT, "all", status=2)
                self.assertIn(message, p.stderr)

    def test_shell_assignment_and_unexport(self):
        for mode in ENGINES:
            self.tree("export\nLOCAL != printf 'one\\ntwo\\n\\n'\n"
                      "unexport SECRET = file\nexport = named\n"
                      "all:\n\t@echo '$(LOCAL):$(SECRET):$(export)'/$$SECRET > result\n")
            self.build(mode, "all")
            self.assertEqual((self.cwd / "result").read_text(), "one two :file:named/\n")


if __name__ == "__main__":
    unittest.main()
