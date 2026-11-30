"""Benchmark-only peer schedulers for //donner/benchmarks/tasks.

These repositories exist only for the scheduler peer benchmark. MODULE.bazel imports this
extension with `dev_dependency = True`, so modules that depend on Donner never fetch them, and
//donner/benchmarks/tasks:peer_dependency_audit_test fails if a shipped target reaches one.

Each peer is pinned to a release tag and content-pinned by SHA-256: Taskflow, enkiTS and libfork
as their tag source archives, and Filament as the individual `libs/utils` files its JobSystem
needs, fetched at the tag (the full source archive is over 800 MB). oneTBB, the fifth peer,
is not built: its runtime library uses exceptions, which the repository's flags turn off.
Every peer here builds with those flags.
"""

load("@bazel_tools//tools/build_defs/repo:http.bzl", "http_archive")

# Filament's JobSystem and the include closure of its source in libs/utils on Linux and macOS,
# with tracing compiled out: each listed source, the headers it includes under those settings,
# and the source of each header. Paths are relative to the repository root at the tag.
FILAMENT_TAG = "v1.81.0"
FILAMENT_UTILS_FILES = [
    struct(
        path = "LICENSE",
        sha256 = "02d70b593dd8e9355dd8e1ca8d13c303bee5bcaf3065b66ff6e4f534e1e6a2c1",
    ),
    struct(
        path = "libs/utils/include/private/utils/ThreadMap.h",
        sha256 = "d9a21ef08d6a9f8f5aa3b68b6f9f54aa17539171ca7a1f6b240aff9fda2eefc0",
    ),
    struct(
        path = "libs/utils/include/private/utils/Tracing.h",
        sha256 = "0013e0acf5779c81932ccf9684b4733f7e1e14fe8172d6f50edff4b0182357cd",
    ),
    struct(
        path = "libs/utils/include/utils/Allocator.h",
        sha256 = "71cf854a73225cf1ccd3f4beb6fc8cf207340a5e05ee13e0c4a253e96d607c81",
    ),
    struct(
        path = "libs/utils/include/utils/CString.h",
        sha256 = "98f98c25a279ae8c74021f57d5dd1e49166d25ebfa397287346e8e53e40b9a05",
    ),
    struct(
        path = "libs/utils/include/utils/CallStack.h",
        sha256 = "37f47af3bf1c8bdcc09758a20f67a80dabe0f3831cab647e117c9b14d192f483",
    ),
    struct(
        path = "libs/utils/include/utils/Condition.h",
        sha256 = "3a30520ed6d48325ec2c43f21d3984f63b9455e939a69d38e10c326de7e60044",
    ),
    struct(
        path = "libs/utils/include/utils/Hash.h",
        sha256 = "087756b068662d25b29d155798c737dc895639b19165b7c48346cede47190712",
    ),
    struct(
        path = "libs/utils/include/utils/JobSystem.h",
        sha256 = "4f077cb73de92f366e263d8e06bc00d172fe42a203ec7cfeabb3abcfae288c2d",
    ),
    struct(
        path = "libs/utils/include/utils/Log.h",
        sha256 = "89877f788d84d30a1266f74a667a98ffc20b5c2a23bbb999279d7bf2b048b000",
    ),
    struct(
        path = "libs/utils/include/utils/Logger.h",
        sha256 = "7a421d9ad3f1adf31bfc4fddee2ac4cbcfc24a046e2e7d38c786cbf81d721fab",
    ),
    struct(
        path = "libs/utils/include/utils/Mutex.h",
        sha256 = "43a828c2402ffabe0717033407c3e102a1f6163c53d8f67179fc5434cf465dc2",
    ),
    struct(
        path = "libs/utils/include/utils/Panic.h",
        sha256 = "82045ee361a31cd76d25ba2b0766089d9b5893871850fe9c32fa3c52e748c293",
    ),
    struct(
        path = "libs/utils/include/utils/PrivateImplementation-impl.h",
        sha256 = "2f097c8bb45cf48ca627f94fdbe90e69b686a0c23e851d25e86e75b45657c2a3",
    ),
    struct(
        path = "libs/utils/include/utils/PrivateImplementation.h",
        sha256 = "787f781a56a6b65192517f7caf4197d44a990395ec001387f3eb907b96e41d08",
    ),
    struct(
        path = "libs/utils/include/utils/Slice.h",
        sha256 = "066b225ca7aa9e38a247315f6feae107b523a818db34e592df96956d86fa68de",
    ),
    struct(
        path = "libs/utils/include/utils/StaticString.h",
        sha256 = "7443fb09f91140b8a23da75a70d90e87ed5645fb7f5a333697aa035d77838da3",
    ),
    struct(
        path = "libs/utils/include/utils/WorkStealingDequeue.h",
        sha256 = "836d50a65bf828349135b65d1065e4aa27b86c66d9e0e7ec717ff10ed36df005",
    ),
    struct(
        path = "libs/utils/include/utils/algorithm.h",
        sha256 = "40c45b60ded16e2bf148e9364ce388d092fb4b3e8c97e8337e77819107b46ed8",
    ),
    struct(
        path = "libs/utils/include/utils/api_level.h",
        sha256 = "7d9bc0524499010e41fc05f26d5cb3efbea0eaa31a4f1866796a66a9de75f13f",
    ),
    struct(
        path = "libs/utils/include/utils/architecture.h",
        sha256 = "d11cacdcceffae080070fb0efee1b0d9ddc9103a2e95df83f57b6248ad85b15d",
    ),
    struct(
        path = "libs/utils/include/utils/bitset.h",
        sha256 = "156106203a278e4be24e4274395af882268ac5f4840967a19523daa3623a9a20",
    ),
    struct(
        path = "libs/utils/include/utils/compiler.h",
        sha256 = "0bea2528d5dc206f3b832f752b2e55cb68c3669af20969a66e5209f5447c54b1",
    ),
    struct(
        path = "libs/utils/include/utils/debug.h",
        sha256 = "5dd96f50b9358257da3e394a82a0887b217b3b18b238b7fb5a8af28f652b91fe",
    ),
    struct(
        path = "libs/utils/include/utils/memalign.h",
        sha256 = "53371142eff1635524396fff6aaa3f7f0953886b4975132e37d39fc2e8776eba",
    ),
    struct(
        path = "libs/utils/include/utils/ostream.h",
        sha256 = "ade3242b616b8d25eacb0232ef5f8156aa032849141c802e2abc3478cf6e42df",
    ),
    struct(
        path = "libs/utils/include/utils/sstream.h",
        sha256 = "d7ebe0943ade8dd775a50f0e344a1cfa48dc22b8cd0626f56d3d183994abe27f",
    ),
    struct(
        path = "libs/utils/include/utils/generic/Condition.h",
        sha256 = "62f6873b0cf8c34bcc14a7f2b1b1c6eed706d71b1f98a7aeed7692e1750e511c",
    ),
    struct(
        path = "libs/utils/include/utils/generic/Mutex.h",
        sha256 = "f100602422509e73de55219fb630a7d0cbd6bdbcc9fe52240f586a3034f6f058",
    ),
    struct(
        path = "libs/utils/src/Allocator.cpp",
        sha256 = "3e9c9cbccd0b78de983334e97ada850133127b69421b5f60ddc741ccf7f7c987",
    ),
    struct(
        path = "libs/utils/src/CString.cpp",
        sha256 = "78c6cad1e25e7df62e73e2e5fd340e44f28bf0c03af71556d88b7ae688f8b036",
    ),
    struct(
        path = "libs/utils/src/CallStack.cpp",
        sha256 = "dbf476c6014bf75151c436eecd1ad281f0d263206c482f8b081ffb897a5804d6",
    ),
    struct(
        path = "libs/utils/src/JobSystem.cpp",
        sha256 = "36e60e0962532abd952f8d221565093ee310b27c0788d748548606faa8de169f",
    ),
    struct(
        path = "libs/utils/src/Log.cpp",
        sha256 = "d26eaec86aee86ffd0ebb0597dbf4a5d9fdbd63a516bf1c66abdb3a941581679",
    ),
    struct(
        path = "libs/utils/src/Panic.cpp",
        sha256 = "dc64cc74ee93b6615c10080bfcb9d5ac9caf31becf62271d70f64e4208f04f45",
    ),
    struct(
        path = "libs/utils/src/api_level.cpp",
        sha256 = "9b7579f5b118bdd1a703be30273a18e40adf8d3a234befa850cd24153c27b816",
    ),
    struct(
        path = "libs/utils/src/architecture.cpp",
        sha256 = "7a455736883a657c24ad67780cd27c781c54c8975a16e74d4df1e167fd3cf836",
    ),
    struct(
        path = "libs/utils/src/debug.cpp",
        sha256 = "9d497030a7758908219bc53df54e04e344b219349ef1274aaa6e6df7fb5d3376",
    ),
    struct(
        path = "libs/utils/src/ostream.cpp",
        sha256 = "01a91b7234d4a3d5f1241b568692225e77b3bb3ce26db614845d0fd19e8d4871",
    ),
    struct(
        path = "libs/utils/src/ostream_.h",
        sha256 = "9b8ad9c693a7e71d31c89841a16824589585c7b458aea8c87a62f2b40590183e",
    ),
    struct(
        path = "libs/utils/src/sstream.cpp",
        sha256 = "7b024e17f37e03b58a74d8f479847d2887633275a87efd84d25ee785a41c48ae",
    ),
]

def _filament_utils_impl(rctx):
    for f in FILAMENT_UTILS_FILES:
        rctx.download(
            url = "https://raw.githubusercontent.com/google/filament/%s/%s" % (
                FILAMENT_TAG,
                f.path,
            ),
            output = f.path,
            sha256 = f.sha256,
        )
    rctx.symlink(rctx.attr.build_file, "BUILD.bazel")

_filament_utils = repository_rule(
    implementation = _filament_utils_impl,
    attrs = {"build_file": attr.label(mandatory = True)},
)

def _scheduler_peers_impl(_mctx):
    http_archive(
        name = "taskflow",
        build_file = "//third_party/scheduler_peers:BUILD.taskflow",
        sha256 = "2107f90e315e48a676922010b036357ff2b0c6b9160ce17fa9396e5860b1d715",
        strip_prefix = "taskflow-4.1.0",
        urls = ["https://github.com/taskflow/taskflow/archive/refs/tags/v4.1.0.tar.gz"],
    )
    http_archive(
        name = "enkits",
        build_file = "//third_party/scheduler_peers:BUILD.enkits",
        sha256 = "8373b6199d56816bd3ba58432eae74e2ebd5afcfdffb723073cc34730b189fd5",
        strip_prefix = "enkiTS-1.12",
        urls = ["https://github.com/dougbinks/enkiTS/archive/refs/tags/v1.12.tar.gz"],
    )
    http_archive(
        name = "libfork",
        build_file = "//third_party/scheduler_peers:BUILD.libfork",
        sha256 = "53f23f0d27bb0753c0b03132f3c17bf8099617f037a2389a04e85fdd6f2736e8",
        strip_prefix = "libfork-3.8.0",
        urls = ["https://github.com/ConorWilliams/libfork/archive/refs/tags/v3.8.0.tar.gz"],
    )
    _filament_utils(
        name = "filament_utils",
        build_file = "//third_party/scheduler_peers:BUILD.filament_utils",
    )

scheduler_peers = module_extension(implementation = _scheduler_peers_impl)
