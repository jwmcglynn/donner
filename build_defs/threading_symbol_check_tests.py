"""Tests the attribution and allow-list logic of threading_symbol_check.py."""

import json
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from build_defs import threading_symbol_check as check

_MUTEX_LOCK = "std::__1::mutex::lock()"
_GUARD = "std::__1::lock_guard<std::__1::mutex>::lock_guard[abi:ne200100](std::__1::mutex&)"
_ALLOWLIST = {
    "Gate": {
        "reason": "test",
        "functions": ["donner::Gate::lock"],
        "rules": ["std::mutex"],
    },
}


class QualifiedNameTest(unittest.TestCase):

    def test_drops_parameters_and_return_type(self):
        self.assertEqual(check.qualified_name("donner::Gate::lock(int) const"),
                         "donner::Gate::lock")
        self.assertEqual(
            check.qualified_name(
                "void std::__1::condition_variable::wait<donner::Gate::f()::'lambda'()>"
                "(std::__1::unique_lock<std::__1::mutex>&)"),
            "std::__1::condition_variable::wait<donner::Gate::f()::'lambda'()>")

    def test_lambda_belongs_to_its_function(self):
        self.assertEqual(check.qualified_name("donner::Gate::f()::'lambda'()::operator()() const"),
                         "donner::Gate::f")


class ForbiddenRulesTest(unittest.TestCase):

    def test_matches_types_inside_template_arguments(self):
        self.assertEqual(check.forbidden_rules(_GUARD), {"std::mutex"})
        self.assertEqual(check.forbidden_rules("__cxa_guard_acquire"), {"__cxa_guard_*"})
        self.assertEqual(check.forbidden_rules("_pthread_create"), {"pthread_create"})

    def test_ignores_donner_lock_type_and_this_thread(self):
        self.assertEqual(check.forbidden_rules("donner::Mutex::lock()"), set())
        self.assertEqual(check.forbidden_rules("std::__1::this_thread::get_id()"), set())


# One symbol per thread-creation family, as libstdc++ and libc++ spell them after demangling.
_CREATION = {
    "pthread_create": ["pthread_create", "_pthread_create"],
    "std::thread": [
        "std::thread::_M_start_thread(std::unique_ptr<std::thread::_State, "
        "std::default_delete<std::thread::_State> >, void (*)())",
        "std::thread::_State::~_State()",
        "std::__1::thread::~thread()",
        "std::__1::__thread_struct::__thread_struct()",
        "void* std::__1::__thread_proxy[abi:ne200100]<std::__1::tuple<std::__1::unique_ptr<"
        "std::__1::__thread_struct>, donner::f()::$_0>>(void*)",
    ],
    "std::jthread": [
        "std::jthread::jthread<donner::f()::{lambda()#1}>(donner::f()::{lambda()#1}&&)",
        "std::__1::jthread::~jthread()",
    ],
    "std::async": [
        "std::future<void> std::async<donner::f()::{lambda()#1}>(std::launch, "
        "donner::f()::{lambda()#1}&&)",
        "std::__future_base::_Async_state_commonV2::_M_complete_async()",
        "std::__future_base::_Async_state_impl<std::thread::_Invoker<std::tuple<"
        "donner::f()::{lambda()#1}> >, void>::~_Async_state_impl()",
        "std::__future_base::_Deferred_state<std::thread::_Invoker<std::tuple<"
        "donner::f()::{lambda()#1}> >, void>::_M_complete_async()",
        "std::__1::future<void> std::__1::async[abi:ne200100]<donner::f()::$_0>("
        "std::__1::launch, donner::f()::$_0&&)",
        "std::__1::__async_assoc_state<void, std::__1::__async_func<donner::f()::$_0>>::"
        "__execute()",
        "std::__1::future<void> std::__1::__make_deferred_assoc_state[abi:ne200100]<void, "
        "std::__1::__async_func<donner::f()::$_0>>(std::__1::__async_func<donner::f()::$_0>&&)",
    ],
}

_ASYNC_INSTANCE = _CREATION["std::async"][4]
_DOCUMENT_STATE = "donner::svg::DocumentState::DocumentState()"
_DOCUMENT_STATE_ALLOWLIST = {
    "DocumentState": {
        "reason": "test",
        "functions": ["donner::svg::DocumentState::DocumentState"],
        "rules": ["std::condition_variable", "std::mutex"],
    },
}


class ThreadCreationRulesTest(unittest.TestCase):

    def test_each_family_matches_its_rule(self):
        for rule, symbols in _CREATION.items():
            for symbol in symbols:
                with self.subTest(symbol=symbol):
                    self.assertIn(rule, check.forbidden_rules(symbol))
                    self.assertTrue(check.forbidden_rules(symbol) & check.THREAD_CREATION)

    def test_ignores_futures_without_async_and_donner_names(self):
        self.assertEqual(check.forbidden_rules("std::__1::future<void>::get()"), set())
        self.assertEqual(check.forbidden_rules("donner::svg::asyncRender()"), set())
        self.assertEqual(check.forbidden_rules("donner::Thread::start()"), set())

    def test_each_family_is_a_finding_in_its_caller(self):
        for rule, symbols in _CREATION.items():
            for symbol in symbols:
                with self.subTest(symbol=symbol):
                    findings = check.object_findings({symbol}, {"donner::f()": {symbol}})
                    self.assertEqual(len(findings), 1)
                    self.assertEqual(findings[0][0], "donner::f()")
                    self.assertIn(rule, findings[0][2])

    def test_allow_list_never_covers_thread_creation(self):
        permissive = {"All": {"reason": "test", "functions": ["donner::f"],
                              "rules": sorted(check.FORBIDDEN)}}
        for rule in check.THREAD_CREATION:
            with self.subTest(rule=rule):
                self.assertIsNone(check._allowed_by(permissive, "donner::f()", {rule}))

    def test_load_allowlist_rejects_thread_creation_rules(self):
        for rule in check.THREAD_CREATION:
            with self.subTest(rule=rule), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "allowlist.json"
                path.write_text(json.dumps(
                    {"E": {"reason": "test", "functions": ["donner::f"], "rules": [rule]}}))
                with self.assertRaises(SystemExit):
                    check.load_allowlist(str(path))


class ParseNmTest(unittest.TestCase):

    def test_collects_weak_undefined_and_defined_creation_functions(self):
        output = "\n".join([
            "Worker.o:",
            "0000000000000000 W " + _ASYNC_INSTANCE,
            "0000000000000000 W std::__1::lock_guard<std::__1::mutex>::~lock_guard()",
            "0000000000000000 T donner::Worker::run()",
            "                 w pthread_create",
            "                 U std::__1::mutex::lock()",
            "                 U memcpy",
        ])
        self.assertEqual(check.parse_nm(output, "lib.a"), {
            "Worker.o": {_ASYNC_INSTANCE, "pthread_create", "std::__1::mutex::lock()"},
        })


class CheckTest(unittest.TestCase):
    """Runs check() over synthetic nm and objdump output of one DocumentState object."""

    def _check(self, nm_lines, objdump_lines):
        outputs = {
            "nm": "\n".join(["DocumentState.o:", *nm_lines]),
            "objdump": "\n".join([
                "lib.a(DocumentState.o):\tfile format elf64-littleaarch64",
                "",
                "0000000000000000 <" + _DOCUMENT_STATE + ">:",
                *["\t\t0000000000000010:  R_AARCH64_CALL26\t" + s for s in objdump_lines],
            ]),
        }
        with mock.patch.object(check, "_run", lambda command, archive: outputs[command[0]]):
            return check.check(["nm"], ["objdump"], _DOCUMENT_STATE_ALLOWLIST,
                               [("//donner/svg:document", "lib.a")])

    def test_allowed_mutex_passes(self):
        lines = self._check(["                 U std::__1::mutex::lock()"],
                            ["std::__1::mutex::lock()"])
        self.assertTrue(lines[0].startswith("PASS"), lines)

    def test_async_in_allow_listed_function_fails(self):
        # The DocumentState entry allows mutexes in this function; a std::async instance it calls,
        # defined in the object with no undefined symbol of its own, is still a finding.
        lines = self._check(["0000000000000000 W " + _ASYNC_INSTANCE,
                             "                 U std::__1::mutex::lock()"],
                            ["std::__1::mutex::lock()", _ASYNC_INSTANCE])
        self.assertTrue(lines[-1].startswith("FAIL"), lines)
        forbidden = [line for line in lines if line.startswith("FORBIDDEN")]
        self.assertEqual(len(forbidden), 1, lines)
        self.assertIn(_DOCUMENT_STATE, forbidden[0])
        self.assertIn("std::async", forbidden[0])

    def test_thread_creation_in_allow_listed_function_fails(self):
        for rule, symbols in _CREATION.items():
            for symbol in symbols:
                with self.subTest(symbol=symbol):
                    lines = self._check(["                 U " + symbol], [symbol])
                    self.assertTrue(lines[-1].startswith("FAIL"), lines)
                    self.assertTrue(any(line.startswith("FORBIDDEN") and rule in line
                                        for line in lines), lines)


class ObjectFindingsTest(unittest.TestCase):

    def test_library_wrapper_is_attributed_to_its_caller(self):
        functions = {
            _GUARD: {_MUTEX_LOCK},
            "donner::Style::run()": {_GUARD},
        }
        findings = check.object_findings({_MUTEX_LOCK}, functions)
        self.assertEqual(findings, [("donner::Style::run()", _GUARD, {"std::mutex"})])

    def test_reference_from_data_is_a_finding(self):
        findings = check.object_findings({"pthread_create"}, {"donner::f()": set()})
        self.assertEqual(len(findings), 1)
        self.assertIn("no function", findings[0][0])

    def test_allow_list_covers_only_named_function_and_rules(self):
        self.assertEqual(
            check._allowed_by(_ALLOWLIST, "donner::Gate::lock()", {"std::mutex"}), "Gate")
        self.assertIsNone(check._allowed_by(_ALLOWLIST, "donner::Gate::unlock()", {"std::mutex"}))
        self.assertIsNone(check._allowed_by(_ALLOWLIST, "donner::Gate::lock()",
                                            {"std::mutex", "std::thread"}))

    def test_resolve_tool_falls_back_when_toolchain_path_is_empty(self):
        self.assertEqual(check._resolve_tool("/custom/llvm-nm", "nm"), "/custom/llvm-nm")
        resolved = check._resolve_tool("", "nm")
        self.assertTrue(resolved.endswith("nm"), resolved)

    def test_macho_temp_label_uses_nm_defined_function_name(self):
        nm_out = (
            "a.o:\n"
            "0000000000000000 T donner::Gate::lock()\n"
            "0000000000000000 t ltmp0\n"
        )
        defined_at = check.parse_nm_defined_addresses(nm_out, "a.o")
        od_out = (
            "liba.a(a.o):\tfile format mach-o arm64\n"
            "0000000000000000 <ltmp0>:\n"
            "\t\t0000000000000010:  ARM64_RELOC_BRANCH26\t__ZNSt3__15mutex4lockEv\n"
        )
        parsed = check.parse_objdump(od_out, "a.o", defined_at)
        self.assertEqual(parsed["a.o"]["donner::Gate::lock()"], {"__ZNSt3__15mutex4lockEv"})

    def test_resolve_cxxfilt_prefers_sibling_llvm_cxxfilt(self):
        with tempfile.TemporaryDirectory() as directory:
            nm_path = Path(directory) / "llvm-nm"
            cxxfilt_path = Path(directory) / "llvm-cxxfilt"
            nm_path.write_text("")
            cxxfilt_path.write_text("")
            self.assertEqual(check._resolve_cxxfilt(str(nm_path)), str(cxxfilt_path))

    def test_wasm_libcxx_abi_v2_and_decimal_relocation_offset(self):
        self.assertEqual(check.forbidden_rules("std::__2::mutex::lock()"), {"std::mutex"})
        self.assertEqual(check.forbidden_rules("std::__2::thread::join()"), {"std::thread"})
        self.assertEqual(check.forbidden_rules("std::__2::condition_variable::wait()"),
                         {"std::condition_variable"})
        od_out = (
            "libsvg.a(SVGDocument.o):\tfile format wasm\n"
            "00001c00 <donner::svg::SVGDocument::SVGDocument()>:\n"
            "\t\t\t00001c0f:  R_WASM_FUNCTION_INDEX_LEB\t_ZNSt3__25mutex4lockEv+0\n"
        )
        parsed = check.parse_objdump(od_out, "SVGDocument.o")
        self.assertEqual(
            parsed["SVGDocument.o"]["donner::svg::SVGDocument::SVGDocument()"],
            {"_ZNSt3__25mutex4lockEv"},
        )
        nm_raw = (
            "SVGDocument.o:\n"
            "         U _ZNSt3__25mutex4lockEv\n"
            "         U _Z9unchangedv\n"
            "00001c00 W _ZNSt3__210lock_guardINS_5mutexEEC2B8nn210108ERS1_\n"
        )
        nm_dem = (
            "SVGDocument.o:\n"
            "         U std::__2::mutex::lock()\n"
            "         U _Z9unchangedv\n"
            "00001c00 W std::__2::lock_guard<std::__2::mutex>::lock_guard[abi:nn210108](std::__2::mutex&)\n"
        )
        nm_map = check._mangled_to_demangled_from_nm(nm_raw, nm_dem)
        self.assertNotIn("_Z9unchangedv", nm_map)
        self.assertNotIn("ZNSt3__25mutex4lockEv", nm_map)
        demangled = check._demangle_mangled_relocations(parsed, None, nm_map)
        self.assertEqual(
            demangled["SVGDocument.o"]["donner::svg::SVGDocument::SVGDocument()"],
            {"std::__2::mutex::lock()"},
        )
        self.assertEqual(
            nm_map["_ZNSt3__210lock_guardINS_5mutexEEC2B8nn210108ERS1_"],
            "std::__2::lock_guard<std::__2::mutex>::lock_guard[abi:nn210108](std::__2::mutex&)",
        )

    def test_load_allowlist_rejects_non_list_functions(self):
        with tempfile.TemporaryDirectory() as directory:
            allowlist_path = Path(directory) / "allowlist.json"
            allowlist_path.write_text(json.dumps({
                "Gate": {
                    "reason": "test",
                    "functions": "donner::Gate::lock",
                    "rules": ["std::mutex"],
                },
            }))
            with self.assertRaises(SystemExit):
                check.load_allowlist(str(allowlist_path))


if __name__ == "__main__":
    unittest.main()
