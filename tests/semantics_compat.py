#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Make syntax, inherited state and regeneration with portable fixtures."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()
MODES = ((), ("--ninja",), ("--emit-ninja=.",))


class MakeSemantics(unittest.TestCase):
    def cases(self, makefile, files=None, modes=MODES):
        for mode in modes:
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as temp:
                self.root = Path(temp)
                self.mode = mode
                for name, content in {"Makefile": makefile, **(files or {})}.items():
                    path = self.root / name
                    path.parent.mkdir(exist_ok=True, parents=True)
                    path.write_text(content)
                try:
                    yield self.root
                except GeneratorExit:
                    # Let the caller's assertion be the only failure. A
                    # subTest would otherwise swallow close() and yield again.
                    return

    def invoke(self, *args, launch=True, cwd=None, fail=False, jobs=4, **extra):
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("MAKE", "KATI_", "OMKTR_"))} | extra
        env = {k: v for k, v in env.items() if v is not None}

        def run(cmd, path):
            p = subprocess.run(cmd, cwd=path, env=env, text=True, capture_output=True, timeout=20)
            self.assertEqual(p.returncode == 0, not fail, (cmd, p.stdout, p.stderr))
            return p

        result = run([BINARY, *self.mode, *args], self.root)
        if self.mode == MODES[2] and launch and not fail:
            run(["sh", "./ninja.sh", f"-j{jobs}"], cwd or self.root)
        return result

    def test_extra_prerequisite_alone_invalidates_existing_output(self):
        for root in self.cases(
                ".PHONY: all\nall: output\n"
                "output: .EXTRA_PREREQS := config\n"
                "output: input\n"
                "\t@echo '$<:$^:$+:$|:$?' >> actions\n"
                "\t@cp $< $@\n", {"input": "payload", "config": "initial"}):
            for name in ("input", "config"):
                os.utime(root / name, (1, 1))
            self.invoke()
            first = "input:input:input::input\n"
            self.assertEqual((root / "actions").read_text(), first)
            os.utime(root / "output", (2, 2))
            self.invoke()
            self.assertEqual((root / "actions").read_text(), first)
            os.utime(root / "config", (3, 3))
            for _ in range(2):
                self.invoke()
                self.assertEqual((root / "actions").read_text(), first + "input:input:input::\n")
            self.assertEqual((root / "output").read_text(), "payload")

    def test_linker_default_and_precedence(self):
        for root in self.cases(
                ".PHONY: all\nall:\n"
                "\t@printf '%s' '$(LD):$(origin LD)' > result\n"):
            for flags, env, expected in (
                    ((), None, "ld:default"), (("-r",), None, "ld:default"),
                    (("-R",), None, ":undefined"), ((), "", ":environment"),
                    ((), "cross-ld", "cross-ld:environment"),
                    (("LD=ld.lld",), "cross-ld", "ld.lld:command line"),
                    (("--eval=LD = local",), "cross-ld", "local:file"),
                    (("--eval=LD += -r",), None, "ld -r:file")):
                self.invoke(*flags, LD=env)
                self.assertEqual((root / "result").read_text(), expected, flags)

    def test_implicit_tool_variables_are_recursive_defaults(self):
        for root in self.cases(
                "CXX = my-cxx\nCXXFLAGS = -O1\nASFLAGS = -g\n"
                "all:\n"
                "\t@echo '$(AS):$(origin AS):$(origin COMPILE.cpp):$(origin LINK.cc)' > result\n"
                "\t@echo '$(strip $(COMPILE.s)):$(strip $(COMPILE.cpp)):$(strip $(LINK.C))' >> result\n"):
            self.invoke(AS=None, CPPFLAGS=None, LDFLAGS=None, TARGET_ARCH=None, TARGET_MACH=None)
            self.assertEqual((root / "result").read_text(),
                             "as:default:default:default\nas -g:my-cxx -O1 -c:my-cxx -O1\n")

    def test_target_append_origin_follows_assignment(self):
        for root in self.cases(
                "all: LD += flag\nall: INHERITED += suffix\n"
                "all:\n\t@printf '%s' '$(LD):$(origin LD)|"
                "$(INHERITED):$(origin INHERITED)' > result\n"):
            self.invoke(LD=None, INHERITED="env")
            self.assertEqual((root / "result").read_text(),
                             "ld flag:file|env suffix:file")

    def test_private_override_linker_append(self):
        for modifiers in ("private override", "override\tprivate"):
            for root in self.cases(
                    f"all: {modifiers} LD += -u keep_me\n"
                    "all: LD += ignored\n"
                    "all: child plain\n"
                    "plain: LD += ignored\n"
                    "all child plain:\n\t@printf '%s' '$(LD):$(origin LD)' > $@\n"):
                self.invoke("-j4", "LD=ld", "all")
                self.assertEqual((root / "all").read_text(), "ld -u keep_me:override")
                self.assertEqual((root / "child").read_text(), "ld:command line")
                self.assertEqual((root / "plain").read_text(), "ld:command line")

    def test_recursive_override_appends_once_to_original_command_line_value(self):
        for root in self.cases(
                "X = file\n"
                "override X += extra\n"
                ".PHONY: all child\n"
                "all:\n"
                "\t@echo '$(X):$(origin X):$(flavor X)' > parent\n"
                "\t@$(MAKE) child\n"
                "child:\n"
                "\t@echo '$(X):$(origin X):$(flavor X)' > child\n"):
            for assignment, flavor in (("X=cli", "recursive"), ("X:=cli", "simple")):
                self.invoke(assignment, "all")
                for name in ("parent", "child"):
                    self.assertEqual((root / name).read_text(), f"cli extra:override:{flavor}\n")
            self.invoke("--eval=MAKEOVERRIDES =", "X=cli", "all")
            self.assertEqual((root / "child").read_text(), "file extra:override:recursive\n")

    def test_multiline_argv_is_one_assignment_including_in_children(self):
        for root in self.cases(
                "export RAW := $(value VGX_BUILD)\n"
                "all: parent\n\t@$(MAKE) child\n"
                ".PHONY: all parent child\n"
                "parent child:\n"
                "\t@printf '%s' \"$$RAW\" > $@.raw\n"
                "\t@printf '%s' \"$$VGX_BUILD\" > $@.expanded\n"
                "\t@printf '%s' '$(origin VGX_BUILD):$(origin OTHER)' > $@.origin\n"):
            for assignment, raw in (
                    ("VGX_BUILD=line1\nline2", "line1\nline2"),
                    ("VGX_BUILD:=one\r\n$(PART)\\n\r", "one\r\ntail\\n\r"),
                    ("VGX_BUILD=\none\\\ntwo # hash\nOTHER=yes\n$(PART)\n",
                     "\none\\\ntwo # hash\nOTHER=yes\n$(PART)\n")):
                self.invoke("PART=tail", assignment, "all", OTHER=None)
                for name in ("parent", "child"):
                    self.assertEqual((root / (name + ".raw")).read_bytes(), raw.encode())
                    self.assertEqual((root / (name + ".expanded")).read_bytes(),
                                     raw.replace("$(PART)", "tail").encode())
                    self.assertEqual((root / (name + ".origin")).read_text(),
                                     "command line:undefined")

    def test_invalid_argv_assignment_has_a_diagnostic(self):
        for root in self.cases("all:\n\t@touch ran\n"):
            for invalid in ("=empty\nnext", "bad\nname=value"):
                result = self.invoke(invalid, fail=True)
                self.assertIn("command line", result.stderr)
                self.assertNotIn("asts.size()", result.stderr)
                self.assertFalse((root / "ran").exists())

    def test_order_only_names_are_unique_and_exclude_normal_inputs(self):
        for rule in ("out: a b a | c a c b d", "out:: a b a | c a c b d",
                     "out: | a c d\nout: a b a | c"):
            for root in self.cases(
                    rule + "\n\t@printf '%s' '$<:$^:$+:$|:$?' > result\n",
                    dict.fromkeys("abcd", "")):
                self.invoke("-j4", "out")
                self.assertEqual((root / "result").read_text(), "a:a b:a b a:c d:a b")

    def test_merged_prerequisites_use_first_mention_for_unique_lists(self):
        for source in ("out: a b c b\nout: | c b d",
                       ".SECONDEXPANSION:\nEARLY = c b\nout: a b c b\nout: | $$(EARLY) d"):
            for root in self.cases(
                    source + "\n\t@printf '%s' '$<:$^:$+:$|:$?' > result\n",
                    dict.fromkeys("abcd", "")):
                self.invoke("out")
                self.assertEqual((root / "result").read_text(), "a:c b a:a b c b:d:c b a")

    def test_automatic_variables_are_not_replayed_across_targets(self):
        for root in self.cases(
                "all: first second\nfirst second:\n"
                "\t@printf '%s' '$@:$(value @)' > $@\n"):
            self.invoke("--internal-enable-graph-optimization=statement_replay", "-j4", "all")
            for name in ("first", "second"):
                self.assertEqual((root / name).read_text(), f"{name}:{name}")

    def test_virtual_freshness_reaches_recipe_and_double_colon_selection(self):
        for rule, expected in (
                ("out: a b a | gate\n\t@echo '$?' >> result\n", ("b", "a b")),
                ("out:: a\n\t@echo 'left:$?' >> result\n"
                 "out:: b\n\t@echo 'right:$?' >> result\n",
                 ("right:b", "left:a\nright:b"))):
            for root in self.cases(rule, dict.fromkeys(("a", "b", "gate", "out"), "")):
                for name in ("a", "b", "gate"):
                    os.utime(root / name, (1, 1))
                os.utime(root / "out", (2, 2))
                for flags, text in zip((("-W", "./b"), ("-B",)), expected):
                    self.invoke(*flags, "out")
                    self.assertEqual((root / "result").read_text(), text + "\n")
                    (root / "result").unlink()

    def test_implicit_stem_preserves_directory_and_removes_pattern_prefix(self):
        for root in self.cases(
                "lib%.o: %.c\n\t@printf '%s' '$*:$(*D):$(*F):$<' > result\n",
                {"src/nested/x.c": ""}):
            self.invoke("src/nested/libx.o")
            self.assertEqual((root / "result").read_text(), "src/nested/x:src/nested:x:src/nested/x.c")

    def test_automatic_variable_queries(self):
        for root in self.cases(
                "out: a b a | c\n"
                "\t@printf '%s\\n' '$(origin @):$(flavor @):$(value @)' "
                "'$(value <):$(value ^):$(value +):$(value |):$(value ?)' "
                "'$(origin @F):$(flavor @F):$(value @F)' > result\n",
                dict.fromkeys("abc", "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text().splitlines(), [
                "automatic:simple:out", "a:a b:a b a:c:a b", "automatic:recursive:$(notdir $@)"])

    def test_secondary_prerequisites_keep_lexical_order(self):
        for wait in ("", ".WAIT "):
            for root in self.cases(
                    ".SECONDEXPANSION:\nFIRST = a\nLAST = d\n"
                    f"out: $$(FIRST) b a {wait}c | $$(LAST) e\n"
                    "\t@printf '%s' '$<:$^:$+:$|:$?' > result\n",
                    dict.fromkeys("abcde", "")):
                self.invoke("-j4", "out")
                self.assertEqual((root / "result").read_text(), "a:a b c:a b a c:d e:a b c")

    def test_secondary_automatic_inputs_exclude_current_rule(self):
        for root in self.cases(
                ".SECONDEXPANSION:\n"
                "out: a | d\nout: b $$(addsuffix x,$$<) $$| c\n"
                "\t@printf '%s' '$<:$^:$+:$|' > result\n",
                dict.fromkeys(("a", "ax", "b", "c", "d"), "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text(), "b:b ax d c a:b ax d c a:")

    def test_secondary_expansion_promotes_mixed_inputs_for_later_passes(self):
        for root in self.cases(
                ".SECONDEXPANSION:\n"
                "out: a b | a d\nout: c $$+\n"
                "\t@printf '%s' '$<:$^:$+:$|' > result\n",
                dict.fromkeys("abcd", "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text(), "c:c a b:c a b a b a:d")

    def test_double_colon_secondary_inputs_are_independent(self):
        for root in self.cases(
                ".SECONDEXPANSION:\nout:: a | d\n\t@echo '$^:$|' >> result\n"
                "out:: b $$(addsuffix x,$$<) $$|\n\t@echo '$^:$|' >> result\n",
                dict.fromkeys(("a", "b", "d", "ax"), "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text(), "a:d\nb:\n")

    def test_double_colon_implicit_recipe_sees_its_own_inputs(self):
        recipe = "\t@echo '$*:$<:$^:$+:$|:$?' >> result\n"
        for root in self.cases(
                ".SECONDEXPANSION:\nA = a\n"
                "out:: c\n" + recipe +
                "out:: $$(A) $$(addsuffix x,$$<) $$| | d\n"
                "o%: b | e\n" + recipe,
                dict.fromkeys(("a", "b", "bx", "c", "d", "e"), "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text(),
                             ":c:c:c::c\nut:b:b e a bx:b a bx e:d:b e a bx\n")

    def test_double_colon_pattern_expansion_is_local_to_each_rule(self):
        for root in self.cases(
                ".SECONDEXPANSION:\nout:: a | d\nout:: c | e\n"
                "o%: b $$< | $$|\n\t@echo '$<:$^:$+:$|' >> result\n",
                dict.fromkeys("abcde", "")):
            self.invoke("out")
            self.assertEqual((root / "result").read_text(), "b:b a:b a a:d\nb:b c:b c c:e\n")

    def test_secondary_directory_and_file_variables(self):
        for root in self.cases(
                ".SECONDEXPANSION:\ndir/out: dir/input\n"
                "dir/out: $$(@D)/header $$(@F).h $$(<F)\n"
                "\t@echo '$+' > result\n",
                dict.fromkeys(("dir/input", "dir/header", "out.h", "input"), "")):
            self.invoke("dir/out")
            self.assertEqual((root / "result").read_text(), "dir/header out.h input dir/input\n")

    def test_only_first_unquoted_pipe_separates_prerequisites(self):
        for rule in ("out: a|b | c", ".SECONDEXPANSION:\nSEP = |\nout: a $$(SEP) b | c",
                     ".SECONDEXPANSION:\nA = a\nB = b\nout: $$(A)|$$(B) | c",
                     r"out: a a\|b|b | c"):
            for root in self.cases(
                    rule + "\n\t@echo '$^:$|' > result\n",
                    dict.fromkeys(("a", "b", "c", "|", "a|b"), "")):
                self.invoke("out")
                normal = "a a|b" if "\\|" in rule else "a"
                self.assertEqual((root / "result").read_text(), normal + ":b | c\n")

    def test_private_scope_and_shared_child(self):
        for parents in ("left right", "right left"):
            for root in self.cases(
                    "private TOP := global-only\n"
                    "private export LOCAL_ONLY := hidden\n"
                    "BEFORE := $(TOP)\n"
                    "X := original\n"
                    f"all: {parents}\n"
                    "left: private X := secret\n"
                    "left: private export PRIVATE_ENV := secret\n"
                    "right: export private PRIVATE_ENV := other\n"
                    "left right: child\n"
                    "\t@printf '%s' '$(X):$(PRIVATE_ENV)':\"$$PRIVATE_ENV\" > $@\n"
                    "child:\n"
                    "\t@printf '%s' '$(X):$(TOP):$(PRIVATE_ENV):$(BEFORE)':\"$$PRIVATE_ENV$$LOCAL_ONLY\" > child\n"):
                self.invoke("-j4", "all")
                self.assertEqual((root / "child").read_text(), "original:::global-only:")
                self.assertEqual((root / "left").read_text(), "secret:secret:secret")
                self.assertEqual((root / "right").read_text(), "original:other:other")

    def test_private_pattern_and_second_expansion(self):
        for root in self.cases(
                ".SECONDEXPANSION:\n"
                "NAME := normal\n"
                "%.out: private NAME := child\n"
                "all.out: $$(NAME)\n"
                "\t@echo $(NAME) > $@\n"
                "child:\n\t@echo $(NAME) > $@\n"):
            self.invoke("all.out")
            self.assertEqual((root / "all.out").read_text(), "child\n")
            self.assertEqual((root / "child").read_text(), "normal\n")

    def test_goal_selection(self):
        for root in self.cases(
                ".hidden:\n\t@touch wrong\n"
                "first:\n\t@touch wrong\n"
                "EARLY := $(.DEFAULT_GOAL)\n"
                ".DEFAULT_GOAL :=\n"
                "include goals.mk\n"
                "late:\n\t@touch wrong\n",
                {"goals.mk": ".dir/ok:\n\t@echo '$(EARLY):$(.DEFAULT_GOAL)' > selected\n"}):
            listing = self.invoke("--targets", "--json", launch=False)
            self.assertEqual([x["name"] for x in json.loads(listing.stdout)["targets"]
                              if x["default"]], [".dir/ok"])
            self.invoke()
            self.assertEqual((root / "selected").read_text(), "first:.dir/ok\n")
            self.assertFalse((root / "wrong").exists())

    def test_kbuild_directory_goal(self):
        for root in self.cases(
                "obj := .\n"
                ".hidden:\n\t@touch wrong\n"
                "$(obj)/:\n"
                "early := $(.DEFAULT_GOAL)\n"
                "include other.mk\n"
                "$(obj)/: modules.order\n"
                ".: extra\n"
                "modules.order extra:\n"
                "\t@echo '$(early):$(.DEFAULT_GOAL):$(MAKECMDGOALS)' > $@\n"
                ".PHONY: $(obj)/ modules.order extra other .hidden\n",
                {"other.mk": "other:\n\t@touch wrong\n"}):
            for jobs in (1, 4):
                for args in ((), ("-rR",), (".",), ("./",), ("././",), (".//",)):
                    with self.subTest(jobs=jobs, args=args):
                        self.invoke(f"-j{jobs}", *args, jobs=jobs)
                        expected = "" if args in ((), ("-rR",)) else "."
                        self.assertFalse((root / "wrong").exists())
                        for name in ("modules.order", "extra"):
                            self.assertEqual((root / name).read_text(), f".:.:{expected}\n")
                            (root / name).unlink()

    def test_directory_goal_order(self):
        for root in self.cases(
                ". .hidden .dir/ ./ other:\n"
                "\t@echo '$@' > selected\n"
                ".PHONY: . .hidden .dir/ other\n"):
            self.invoke()
            self.assertEqual((root / "selected").read_text(), ".dir/\n")

    def test_normalized_directory_goals(self):
        for spelling, goal in ((".", "."), ("./", "."), ("./obj/./sub/", "obj/sub/"),
                               ("./obj/.", "obj/.")):
            for root in self.cases(
                    f".DEFAULT_GOAL := {spelling}\n"
                    "other:\n\t@touch wrong\n"
                    f"{goal}: first\n"
                    "\t@echo '$@:$^' > selected\n"
                    f"{spelling}: second\n"
                    f".PHONY: {goal} first second other\n"):
                listing = self.invoke("--targets", "--json", launch=False)
                self.assertEqual([x["name"] for x in json.loads(listing.stdout)["targets"]
                                  if x["default"]], [goal])
                for args in ((), (spelling,), (goal,)):
                    self.invoke(*args)
                    self.assertEqual((root / "selected").read_text(), f"{goal}:first second\n")
                    (root / "selected").unlink()
                    self.assertFalse((root / "wrong").exists())

    def test_directory_dot_prerequisite(self):
        # glibc's Makerules use a final dot to name the directory via $(@D).
        for root in self.cases(
                "objpfx := $(CURDIR)/obj/\n"
                "all: $(objpfx)a.o $(objpfx)b.o\n"
                "ifeq (,$(wildcard $(objpfx).))\n"
                "before := $(objpfx).\n"
                "$(objpfx).:\n"
                "\t@mkdir -p $(@D)\n"
                "\t@test -d $(@D) && echo '$@:$(@D):$(@F)' >> created\n"
                "endif\n"
                "$(objpfx)%.o: %.c $(before)\n"
                "\t@echo '$^' > $@\n", {"a.c": "", "b.c": ""}):
            self.invoke("-j4")
            for stem in ("a", "b"):
                self.assertEqual((root / "obj" / f"{stem}.o").read_text(),
                                 f"{stem}.c {root}/obj/.\n")
            self.invoke("-j4")
            self.assertEqual((root / "created").read_text(), f"{root}/obj/.:{root}/obj:.\n")

    def test_directory_dot_static_pattern_and_glob(self):
        for root in self.cases(
                "all: src/*/. | out/.\n"
                "\t@echo '$^:$|' > inputs\n"
                "out/.: %/.: %.in\n"
                "\t@mkdir -p $(@D)\n"
                "\t@echo '$@:$*:$<' >> log\n",
                {"src/one/file": "", "out.in": ""}):
            for count in (1, 1, 2):
                if count == 2:
                    (root / "out").rmdir()
                self.invoke()
                self.assertTrue((root / "out").is_dir())
                self.assertEqual((root / "log").read_text(), "out/.:out:out.in\n" * count)
                self.assertEqual((root / "inputs").read_text(), "src/one/.:out/.\n")

    def test_directory_dot_and_plain_goal_are_distinct(self):
        for root in self.cases(
                ".PHONY: all obj\n"
                "all: obj obj/.\n"
                "obj:\n\t@echo '$@' >> plain\n"
                "obj/.:\n\t@mkdir -p $(@D)\n\t@echo '$@' >> dotted\n"):
            self.invoke()
            self.invoke()
            self.assertTrue((root / "obj").is_dir())
            self.assertEqual((root / "plain").read_text(), "obj\nobj\n")
            self.assertEqual((root / "dotted").read_text(), "obj/.\n")

    def test_existing_directory_dot_input_is_not_a_self_dependency(self):
        for root in self.cases(
                ".PHONY: obj\nobj: obj/.\n\t@echo '$@:$<' > log\n",
                {"obj/input": ""}):
            self.invoke()
            self.assertEqual((root / "log").read_text(), "obj:obj/.\n")

    def test_directory_aliases_keep_producer_prerequisites(self):
        for root in self.cases(
                ".PHONY: all obj force\nall: obj obj/ obj/.\n"
                "obj/ obj/.: force\n\t@echo '$@' >> log\n"
                "obj:\n\t@echo '$@' >> log\n", {"obj/input": ""}):
            self.invoke()
            self.assertCountEqual((root / "log").read_text().splitlines(),
                                  ["obj", "obj/", "obj/."])

    def test_exported_directory_goal_selection(self):
        for root in self.cases(
                ".PHONY: all obj obj/ obj/.\n"
                "all: obj obj/ obj/.\n"
                "obj obj/ obj/.:\n\t@echo '$@' >> selected\n",
                modes=(MODES[2],)):
            self.invoke(launch=False)
            for goal in ("obj/.", "obj/", "obj"):
                subprocess.run(["sh", "./ninja.sh", "-j2", "--", "./" + goal],
                               cwd=root, check=True, capture_output=True, timeout=20)
                self.assertEqual((root / "selected").read_text(), goal + "\n")
                (root / "selected").unlink()

    def test_exported_existing_directory_goal(self):
        for root in self.cases(
                ".PHONY: all obj\nall: obj obj/\n"
                "obj:\n\t@touch wrong\n"
                "obj/:\n\t@mkdir -p $@\n\t@echo '$@' >> created\n",
                modes=(MODES[2],)):
            (root / "obj").mkdir()
            self.invoke(launch=False)
            for existing in (True, False):
                if not existing:
                    (root / "obj").rmdir()
                subprocess.run(["sh", "./ninja.sh", "obj/"], cwd=root,
                               check=True, capture_output=True, timeout=20)
                self.assertFalse((root / "wrong").exists())
                self.assertTrue((root / "obj").is_dir())
                self.assertEqual((root / "created").exists(), not existing)

    def test_shell_assignment_and_immediate_forms(self):
        for root in self.cases(
                "A != printf 'one\\ntwo\\n'; exit 6\n"
                "STATUS := $(.SHELLSTATUS)\n"
                "B != printf '$$(LATE)'\n"
                "LATE ::= first\n"
                "C :::= $(LATE)$$ref\n"
                "C += $(LATE)\n"
                "define D :::=\n$(LATE)$$literal\nendef\n"
                "LATE := next\n"
                "all: E != echo target\n"
                "all:\n\t@printf '%s\\n' '$(A):$(STATUS):$(B):$(E)' "
                "'$(C)' '$(value C)' '$(D)' '$(flavor C)' > result\n"):
            self.invoke("--strict-compat", "all")
            self.assertEqual((root / "result").read_text().splitlines(), [
                "one two:6:next:target", "first$ref next", "first$$ref $(LATE)",
                "first$literal", "recursive"])

    def test_shell_assignment_invalidation(self):
        for root in self.cases("include settings\nall:\n\t@echo '$(S) $(S)' > value\n",
                               {"settings": "S != cat source\n", "source": "first\n"}):
            for text in ("first", "second", "second"):
                (root / "source").write_text(text + "\n")
                self.invoke("all")
                self.assertEqual((root / "value").read_text(), text + " " + text + "\n")

    def test_preloads_and_makefile_list(self):
        for root in self.cases(
                "all:\n\t@echo '$(VALUE):$(MAKEFILE_LIST)' > answer\n",
                {"a.mk": "VALUE = first\nsecret:\n\t@touch wrong\n",
                 "b.mk": "VALUE += second\n", "tail.mk": "# end\n"}):
            args = ("-f", "Makefile", "-f", "tail.mk")
            self.invoke(*args, MAKEFILES="a.mk optional.mk b.mk")
            self.assertEqual((root / "answer").read_text(), "first second:a.mk b.mk Makefile tail.mk\n")
            self.assertFalse((root / "wrong").exists())
            (root / "optional.mk").write_text("VALUE += optional\n")
            self.invoke(*args, MAKEFILES="a.mk optional.mk b.mk")
            self.assertEqual((root / "answer").read_text(),
                             "first optional second:a.mk optional.mk b.mk Makefile tail.mk\n")
            self.invoke(*args)
            self.assertEqual((root / "answer").read_text(), ":Makefile tail.mk\n")

    def test_recursive_restart_and_force(self):
        for root in self.cases(
                "include generated.mk\n"
                "generated.mk:\n\t@echo 'include nested.mk' > $@\n"
                "nested.mk:\n\t@echo 'READY := yes' > $@\n"
                "all:\n"
                "\t@echo '$(READY):$(MAKE_RESTARTS)' > result\n"
                "\t@$(MAKE) -f child.mk child\n",
                {"child.mk": "child:\n\t@echo 'child:$(MAKE_RESTARTS)' >> result\n"}):
            self.invoke("all")
            self.assertEqual((root / "result").read_text(), "yes:2\nchild:\n")
            self.invoke("all")
            self.assertEqual((root / "result").read_text(), "yes:\nchild:\n")
            self.invoke("-B", "all")
            self.assertEqual((root / "result").read_text(), "yes:1\nchild:\n")

    def test_features_and_warnings(self):
        for root in self.cases("all:\n\t@echo '$(.FEATURES)$(UNSET_LOCAL)' > features\n"):
            features = json.loads(self.invoke("--features-json", launch=False).stdout)
            self.assertIn("order-only", features["make_features"])
            self.assertTrue(features["modes"]["direct"]["question"])
            self.assertFalse(features["modes"]["managed"]["question"])
            output = self.invoke("--warn-undefined-variables", "all")
            self.assertEqual((root / "features").read_text().split(), features["make_features"])
            self.assertEqual([s for s in output.stderr.splitlines() if "undefined variable" in s],
                             ["Makefile:2: warning: undefined variable 'UNSET_LOCAL'"])

    def test_eval_output_sync_and_jobserver_style(self):
        for root in self.cases(
                "all:\n\t@echo '$(V):$(filter -O%,$(MAKEFLAGS))' > result\n"
                "\t@$(MAKE) child\n"
                "child:\n\t@echo '$(V):$(filter -O%,$(MAKEFLAGS))' >> result\n"):
            for value in ("first test", "second test"):
                self.invoke("--eval=V := " + value, "--jobserver-style=fifo", "-j4", "-Otarget", "all")
                self.assertEqual((root / "result").read_text(), (value + ":-Otarget\n") * 2)
            if not self.mode:
                self.invoke("--jobserver-style=pipe", "-j2", "all")
            else:
                self.assertIn("fifo", self.invoke("--jobserver-style=pipe", fail=True).stderr)

    def test_pattern_include_peers_share_a_single_remake(self):
        # Kbuild includes ./include/config/auto.conf and its unprefixed
        # .cmd peer. Both must use the same stem for the syncconfig recipe.
        for existing in (False, True):
            files = {"seed": ""}
            if existing:
                files.update({"inc/config": "", "inc/config.cmd": ""})
            for root in self.cases(
                    "all:\n\t@echo '$(READY)' > result\n"
                    "include ./inc/config inc/config.cmd\n"
                    "%/config %/config.cmd: seed\n"
                    "\t@echo '$*' >> remakes\n"
                    "\t@mkdir -p inc\n"
                    "\t@echo 'READY := yes' > inc/config\n"
                    "\t@touch inc/config.cmd\n", files):
                if existing:
                    for name in ("inc/config", "inc/config.cmd"):
                        os.utime(root / name, (1, 1))
                self.invoke("-j8")
                self.invoke("-j8")
                self.assertEqual((root / "remakes").read_text(), "inc\n")
                self.assertEqual((root / "result").read_text(), "yes\n")

    def test_escaped_include_and_warning(self):
        for root in self.cases(
                "include dir\\ name/rules.mk\nall:\n\t@echo '$(LABEL)' > result\n",
                {"dir name/rules.mk": "LABEL := first$(ABSENT)\n"}):
            for text in ("first", "next"):
                (root / "dir name/rules.mk").write_text(f"LABEL := {text}$(ABSENT)\n")
                p = self.invoke("--warn-undefined-variables")
                self.assertEqual((root / "result").read_text(), text + "\n")
                self.assertIn("dir name/rules.mk:1: warning: undefined variable 'ABSENT'", p.stderr)

    def test_eval_precedence_and_output_sync_override(self):
        for root in self.cases(
                "FILE := makefile\n"
                "all:\n\t@$(MAKE) --output-sync=none child\n"
                "child:\n\t@echo '$(FIRST):$(SECOND):$(FILE):$(CLI):$(filter -O%,$(MAKEFLAGS))' > result\n"):
            self.invoke("--eval=FIRST := hello", "-E", "SECOND := $(FIRST) $$cash",
                        "--eval=FILE := early", "--eval=CLI := early", "-Orecurse",
                        "CLI=command", "all")
            self.assertEqual((root / "result").read_text(),
                             "hello:hello $cash:makefile:command:-Onone\n")

    def test_fifo_recursive_output_and_failure(self):
        worker = """import fcntl, json, sys, time
def mark(delta):
    with open("counts", "r+") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        active, peak, done = json.load(f)
        active += delta
        f.seek(0)
        json.dump([active, max(peak, active), done + (delta < 0)], f)
        f.truncate()
mark(1)
print("begin-" + sys.argv[1], flush=True)
time.sleep(.04)
print("finish-" + sys.argv[1], flush=True)
mark(-1)
sys.exit(1 if sys.argv[1] == sys.argv[2] else 0)
"""
        for root in self.cases(
                "all: left right top bottom\n"
                "left right top bottom:\n\t@$(MAKE) -f child.mk SIDE=$@ run\n",
                {"worker.py": worker, "child.mk":
                 "run:\n\t@python3 worker.py '$(SIDE)' '$(FAIL)'\n"},
                modes=MODES[:2]):
            fifo = root / "jobs"
            os.mkfifo(fifo)
            fd = os.open(fifo, os.O_NONBLOCK | os.O_RDWR)
            try:
                for failing in ("", "left"):
                    os.write(fd, b"+")
                    (root / "counts").write_text("[0, 0, 0]")
                    p = self.invoke("--jobserver-style=fifo", "-Otarget", "-k", "all",
                                    f"FAIL={failing}", fail=bool(failing),
                                    MAKEFLAGS=f" -j2 --jobserver-auth=fifo:{fifo}")
                    self.assertEqual(os.read(fd, 8), b"+")
                    active, peak, done = json.loads((root / "counts").read_text())
                    self.assertEqual((active, done), (0, 4))
                    self.assertLessEqual(peak, 2)
                    output = [s for s in p.stdout.splitlines()
                              if s.startswith(("begin-", "finish-"))]
                    self.assertEqual(len(output), 8, (p.stdout, p.stderr))
                    for begin, end in zip(output[::2], output[1::2]):
                        self.assertTrue(begin.startswith("begin-"), output)
                        self.assertEqual(end, begin.replace("begin-", "finish-"))
            finally:
                os.close(fd)

    def test_repeated_directory(self):
        for root in self.cases("all:;@touch wrong\n", {
                "sub/leaf/rules.mk": "all:\n\t@echo '$(CURDIR)' > result\n"}):
            leaf = root / "sub/leaf"
            self.invoke("-C", "sub", "--directory=leaf", "-f", "rules.mk", "all", cwd=leaf)
            self.assertEqual((leaf / "result").read_text().strip(), str(leaf))
            self.invoke("-Csub", "-C", str(leaf), "-f", "rules.mk", cwd=leaf)
            self.invoke("-Cabsent", "-C", str(leaf), "-f", "rules.mk", fail=True)
            self.assertFalse((root / "wrong").exists())

    def test_prefix_change_inside_cached_branch(self):
        for root in self.cases(
                "ifeq ($(SELECT),yes)\ninclude switch.mk\nall:\n>@echo ok > result\n"
                "else\nall:\n\t@echo bad > result\nendif\n",
                {"switch.mk": ".RECIPEPREFIX := >\n"}):
            self.invoke("SELECT=yes")
            self.assertEqual((root / "result").read_text(), "ok\n")

    def test_prefix_recipe_continues_selected_rule_across_endif(self):
        makefile = ("ifeq ($(SELECT),yes)\nifeq (1,1)\ninclude switch.mk\nall:\nendif\n"
                    "{0}@echo first-$@ > result\nelse\nwrong:\nendif\n"
                    "{0}@echo second-$@ >> result\n")
        for root in self.cases(""):
            for prefix in (">", "!"):
                (root / "switch.mk").write_text(f".RECIPEPREFIX := {prefix}\n")
                (root / "Makefile").write_text(makefile.format(prefix))
                self.invoke("SELECT=yes", "all")
                self.assertEqual((root / "result").read_text(), "first-all\nsecond-all\n")

    def test_prefix_does_not_resume_an_unrelated_rule(self):
        for included, tail in (("all:\n", ""), ("", "all:\nX := changed\n")):
            for root in self.cases(
                    "ifeq (1,1)\ninclude switch.mk\n" + tail + "endif\n>@touch wrong\n",
                    {"switch.mk": ".RECIPEPREFIX := >\n" + included}):
                result = self.invoke("all", fail=True)
                self.assertIn("commands commence before first target", result.stderr)
                self.assertFalse((root / "wrong").exists())

    def test_prefix_includes_and_conditionals(self):
        for root in self.cases(
                "ifeq ($(SELECT),ok)\n.RECIPEPREFIX := >\nelse\n.RECIPEPREFIX := !\nendif\n"
                "include nested.mk\n"
                "all: child\n+@echo parent >> result\n"
                ".RECIPEPREFIX :=\n"
                "reset: all\n\t@echo reset >> result\n",
                {"nested.mk": "include child.mk\n.RECIPEPREFIX := +\n",
                 "child.mk": "child:\n>@echo child > result\n"}):
            self.invoke("reset", "SELECT=ok")
            self.assertEqual((root / "result").read_text(), "child\nparent\nreset\n")
            (root / "child.mk").write_text("child:\n!@echo changed > result\n")
            self.invoke("reset", "SELECT=other")
            self.assertEqual((root / "result").read_text(), "changed\nparent\nreset\n")

    def test_eval_and_preload_without_default_file(self):
        for root in self.cases("", {"rules.mk": "all:;@echo preload > result\n"}):
            (root / "Makefile").unlink()
            self.invoke("--eval=all:;@echo eval > result")
            self.assertEqual((root / "result").read_text(), "eval\n")
            self.invoke("all", MAKEFILES="rules.mk")
            self.assertEqual((root / "result").read_text(), "preload\n")

    def test_escaped_default_goal(self):
        for goal in ("", ".DEFAULT_GOAL := two words\n", ".DEFAULT_GOAL := two\\ words\n"):
            for root in self.cases(goal + "two\\ words:\n\t@echo '$@' > result\n"):
                self.invoke()
                self.assertEqual((root / "result").read_text(), "two words\n")

    def test_escaped_depfile_and_json(self):
        for root in self.cases(
                "-include dir\\ name/target.d\nall: dir\\ name/target.o\n"
                "dir\\ name/target.o:\n\t@cp '$<' '$@'\n",
                {"dir name/target.d": "dir\\ name/target.o: dir\\ name/header.h\n",
                 "dir name/header.h": "original"}):
            listing = json.loads(self.invoke("--targets", "--json", launch=False).stdout)
            node = next(t for t in listing["targets"] if t["name"] == "dir name/target.o")
            self.assertEqual(node["prerequisites"], ["dir name/header.h"])
            self.invoke("all")
            output, header = root / "dir name/target.o", root / "dir name/header.h"
            self.assertEqual(output.read_text(), "original")
            header.write_text("updated")
            os.utime(output, (1, 1))
            self.invoke("all")
            self.assertEqual(output.read_text(), "updated")

    def test_escaped_files(self):
        for name, spelling in [("first file", r"first\ file"), ("a#b", r"a\#b"),
                               ("a:b", r"a\:b"), ("a$b", "a$$b"),
                               (r"a\b", r"a\b"), ("dir name/source", r"dir\ name/source")]:
            for root in self.cases(f"all: {spelling}\n{spelling}: input\n"
                                   "\t@printf '%s' '$@' > '$@'\n", {"input": "ok"}):
                path = root / name
                path.parent.mkdir(exist_ok=True)
                self.invoke("all")
                self.assertEqual(path.read_text(), name)
                before = path.stat().st_mtime_ns
                self.invoke("all")
                self.assertEqual(path.stat().st_mtime_ns, before)


if __name__ == "__main__":
    unittest.main()
