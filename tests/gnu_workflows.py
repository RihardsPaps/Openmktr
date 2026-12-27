# SPDX-License-Identifier: MPL-2.0
"""Regression cases from the GNU Make workflow review, with no Make dependency."""

import json
import os
from pathlib import Path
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


if __name__ == "__main__":
    unittest.main()
