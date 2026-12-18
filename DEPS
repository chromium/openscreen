# This file is used to manage the dependencies of the Open Screen repo. It is
# used by gclient to determine what version of each dependency to check out.
#
# For more information, please refer to the official documentation:
#   https://sites.google.com/a/chromium.org/dev/developers/how-tos/get-the-code
#
# When adding a new dependency, please update the top-level .gitignore file
# to list the dependency's destination directory.

use_relative_paths = True
git_dependencies = 'SYNC'

gclient_gn_args_file = 'build/config/gclient_args.gni'
gclient_gn_args = [
  'build_with_chromium',
]

vars = {
  'boringssl_git': 'https://boringssl.googlesource.com',
  'chromium_git': 'https://chromium.googlesource.com',
  'quiche_git': 'https://quiche.googlesource.com',

  # NOTE: we should only reference GitHub directly for dependencies toggled
  # with the "not build_with_chromium" condition.
  'github': 'https://github.com',

  # NOTE: Strangely enough, this will be overridden by any _parent_ DEPS, so
  # in Chromium it will correctly be True.
  'build_with_chromium': False,

  # Needed to download additional clang binaries for processing coverage data
  # (from binaries with GN arg `use_coverage=true`).
  'checkout_clang_coverage_tools': True,

 # Fetch clang-tidy into the same bin/ directory as our clang binary.
  'checkout_clang_tidy': False,

  # Fetch clangd into the same bin/ directory as our clang binary.
  'checkout_clangd': False,

  # Fetch instrumented libraries for using MSAN builds.
  'checkout_configuration': 'default',
  'checkout_instrumented_libraries': 'checkout_linux and checkout_configuration == "default"',

  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling gn
  # and whatever else without interference from each other.
  'gn_version': 'git_revision:16431d5a5a73417e5722db394afe4cc5d12b7892',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling ninja
  # and whatever else without interference from each other.
  'ninja_version': 'version:3@1.12.1.chromium.4',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling buildtools
  # and whatever else without interference from each other.
  'buildtools_revision': '2ecc5e51e430f904fb02e0b54796a0e80eb75a55',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling build
  # and whatever else without interference from each other.
  'build_revision': 'ea8025d38ce87efc45b6fded51b634657194fc6e',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling clang-format
  # and whatever else without interference from each other.
  'clang_format_revision': 'd1b4bad9388fe37f0cddca3eb7f69c0ec7529640',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling libprotobuf-mutator
  # and whatever else without interference from each other.
  'libprotobuf_mutator_revision': '30d66e2b1fdbc41878e658daeff3d8f4da016ace',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling zlib
  # and whatever else without interference from each other.
  'zlib_revision': '51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling jsoncpp
  # and whatever else without interference from each other.
  'jsoncpp_revision': '9af09c4a4abe5928d1f7a6e7ec1c73a565bb362e',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling pybind11
  # and whatever else without interference from each other.
  'pybind11_revision': 'd03662f0984f652b60e7ddce53d3868002275197',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling googletest
  # and whatever else without interference from each other.
  'googletest_revision': '784e0bed096412f1ce2e623283478ad0019411a8',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling boringssl
  # and whatever else without interference from each other.
  'boringssl_revision': '26e8a8acb91a0cfbd2f95bf7245e2eb87d533a2f',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling quiche
  # and whatever else without interference from each other.
  'quiche_revision': 'b8a4aa531a029737bcd741f85314e89775b923b2',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling instrumented_libs
  # and whatever else without interference from each other.
  'instrumented_libs_revision': '301bc7189ff34af9dc88b8fa0907a1e8a064589e',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling abseil
  # and whatever else without interference from each other.
  'abseil_revision': '1fc748ff47859c3a041b9c2d7cfa5dfb22ae4ec6',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling libfuzzer
  # and whatever else without interference from each other.
  'libfuzzer_revision': 'a0f9b3342ad2ff2b106b12ed388772a903d7c3b4',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling libc++
  # and whatever else without interference from each other.
  'libcxx_revision': '21f8f8ad426991333a478901f983ee778262a2bb',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling libc++abi
  # and whatever else without interference from each other.
  'libcxxabi_revision': '2c724179b05bf30cbde94b8220485d0b0912f977',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling llvm-libc
  # and whatever else without interference from each other.
  'llvm_libc_revision': 'a2c6266803b7208fa36f443bac0fd40279ea35c8',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling modp_b64
  # and whatever else without interference from each other.
  'modp_b64_revision': '50685101d51ef9aabbd60c94f52d9e026d39c509',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling googleurl
  # and whatever else without interference from each other.
  'googleurl_revision': '94ff147fe0b96b4cca5d6d316b9af6210c0b8051',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling perfetto
  # and whatever else without interference from each other.
  'perfetto_revision': '824f4cb4041d0a2b1afec66ec553878447bca462',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling rust
  # and whatever else without interference from each other.
  'rust_revision': '3390ebf47d16b0ec292f2c6a28ee04d7f9e48415',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling simple_dns
  # and whatever else without interference from each other.
  'simple_dns_revision': '5c7ec98798d7c9f7d76df7aa3bbe754913ff5159',

  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling tools/clang
  # and whatever else without interference from each other.
  'tools_clang_revision': '9797fe8731c77b6ffe2bf6d622267a4e97f7e846',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling tools/rust
  # and whatever else without interference from each other.
  'tools_rust_revision': '5c306afeefcedba65b2980abbb312c3d7422bd4e',
  # Three lines of non-changing comments so that
  # the commit queue can handle CLs rolling tools/protoc_wrapper
  # and whatever else without interference from each other.
  'tools_protoc_wrapper_revision': 'f4d807a32a69da74fb0766058de0cbed71cfbc17',

  # 'magic' text to tell depot_tools that git submodules should be accepted
  # but parity with DEPS file is expected.
  'SUBMODULE_MIGRATION': 'True',

  # condition to allowlist deps to be synced in Cider. Allowlisting is needed
  # because not all deps are compatible with Cider. Once we migrate everything
  # to be compatible we can get rid of this allowlisting mecahnism and remove
  # this condition. Tracking bug for removing this condition: b/349365433
  'non_git_source': 'True',

  # CPython 3 CIPD package version for Siso hermetic toolchain.
  'cpython3_version': 'version:3@3.11.9.chromium.39',

  # This can be overridden, e.g. with custom_vars, to build clang from HEAD
  # instead of downloading the prebuilt pinned revision.
  'llvm_force_head_revision': False,
}

deps = {
  # A mirror of the corresponding folder in Chromium maintained here:
  # https://chromium.googlesource.com/chromium/src/buildtools/+/refs/heads/main
  #
  # IMPORTANT: Read the instructions at docs/roll_deps.md
  'buildtools': {
    'url': Var('chromium_git') + '/chromium/src/buildtools' +
      '@' + Var('buildtools_revision'),
  },

  # A mirror of the corresponding folder in Chromium maintained here:
  # https://chromium.googlesource.com/chromium/src/build/+/refs/heads/main
  'build': {
    'url': Var('chromium_git') + '/chromium/src/build' +
      '@' + Var('build_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/clang-format/script': {
    'url': Var('chromium_git') +
      '/external/github.com/llvm/llvm-project/clang/tools/clang-format.git' +
      '@' + Var('clang_format_revision'),
    'condition': 'not build_with_chromium',
  },
  'buildtools/linux64': {
    'packages': [
      {
        'package': 'gn/gn/linux-amd64',
        'version': Var('gn_version'),
      }
    ],
    'dep_type': 'cipd',
    'condition': 'host_os == "linux" and not build_with_chromium',
  },
  'buildtools/mac': {
    'packages': [
      {
        'package': 'gn/gn/mac-${{arch}}',
        'version': Var('gn_version'),
      }
    ],
    'dep_type': 'cipd',
    'condition': 'host_os == "mac" and not build_with_chromium',
  },
  'buildtools/win': {
    'packages': [
      {
        'package': 'gn/gn/windows-amd64',
        'version': Var('gn_version'),
      }
    ],
    'dep_type': 'cipd',
    'condition': 'host_os == "win"',
  },

  # Always download Linux x64 package regardless of host OS for RBE workers.
  'third_party/cpython3/linux-amd64': {
    'packages': [
      {
        'package': 'infra/3pp/tools/cpython3/linux-amd64',
        'version': Var('cpython3_version'),
      },
    ],
    'condition': 'not build_with_chromium and non_git_source',
    'dep_type': 'cipd',
  },

  # Host platform package.
  'third_party/cpython3/host': {
    'packages': [
      {
        'package': 'infra/3pp/tools/cpython3/${{platform}}',
        'version': Var('cpython3_version'),
      },
    ],
    'condition': 'not build_with_chromium and non_git_source',
    'dep_type': 'cipd',
  },

  'third_party/ninja': {
    'packages': [
      # https://chrome-infra-packages.appspot.com/p/infra/3pp/tools/ninja
      {
        'package': 'infra/3pp/tools/ninja/${{platform}}',
        'version': Var('ninja_version'),
      }
    ],
    'dep_type': 'cipd',
    'condition': 'not build_with_chromium',
  },

  'third_party/libprotobuf-mutator/src': {
    'url': Var('chromium_git') +
      '/external/github.com/google/libprotobuf-mutator.git' +
      '@' + Var('libprotobuf_mutator_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/zlib/src': {
    'url': Var('github') +
      '/madler/zlib.git' +
      '@' + Var('zlib_revision'), # version 1.3.1
    'condition': 'not build_with_chromium',
  },

  'third_party/jsoncpp/src': {
    'url': Var('chromium_git') +
      '/external/github.com/open-source-parsers/jsoncpp.git' +
      '@' + Var('jsoncpp_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/pybind11/src': {
    'url': Var('github') +
      '/pybind/pybind11.git' +
      '@' + Var('pybind11_revision'), # 3.0.4
    'condition': 'not build_with_chromium',
  },

  # googletest now recommends "living at head," which is a bit of a crapshoot
  # because regressions land upstream frequently.  This is a known good revision.
  'third_party/googletest/src': {
    'url': Var('chromium_git') +
      '/external/github.com/google/googletest.git' +
      '@' + Var('googletest_revision'),
    'condition': 'not build_with_chromium',
  },

  # Make sure to also update ./third_party/boringssl/README.chromium's
  # `Revision:` field when updating this dependency.
  'third_party/boringssl/src': {
    'url' : Var('boringssl_git') + '/boringssl.git' +
      '@' + Var('boringssl_revision'),
    'condition': 'not build_with_chromium',
  },

  # To roll forward, typically it is best to match Chrome's version by using
  # quiche_revision from chromium/src/DEPS. Coordination with the QUICHE
  # maintainers may be needed for some breaking changes.
  'third_party/quiche/src': {
    'url': Var('quiche_git') + '/quiche.git' +
      '@' + Var('quiche_revision'),  # 2026-05-07
    'condition': 'not build_with_chromium',
  },

  'third_party/instrumented_libs': {
    'url': Var('chromium_git') + '/chromium/third_party/instrumented_libraries.git' +
      '@' + Var('instrumented_libs_revision'),
    'condition': 'not build_with_chromium',
  },

  # Abseil recommends living at head; we take a revision from one of the LTS
  # tags.  Chromium has forked abseil for reasons and it seems to be rolled
  # frequently, but LTS should generally be safe for interop with Chromium code.
  'third_party/abseil/src': {
    'url': Var('chromium_git') +
      '/external/github.com/abseil/abseil-cpp.git' + '@' +
      Var('abseil_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/libfuzzer/src': {
    'url': Var('chromium_git') +
      '/external/github.com/llvm/llvm-project/compiler-rt/lib/fuzzer.git' +
      '@' + Var('libfuzzer_revision'),
    'condition': 'not build_with_chromium',
  },

  # IMPORTANT: Read the instructions at docs/roll_deps.md
  'third_party/libc++/src': {
    'url': Var('chromium_git') +
    '/external/github.com/llvm/llvm-project/libcxx.git' + '@' + Var('libcxx_revision'),
    'condition': 'not build_with_chromium',
  },

  # IMPORTANT: Read the instructions at docs/roll_deps.md
  'third_party/libc++abi/src': {
    'url': Var('chromium_git') +
    '/external/github.com/llvm/llvm-project/libcxxabi.git' + '@' + Var('libcxxabi_revision'),
    'condition': 'not build_with_chromium',
  },
  'third_party/llvm-build/Release+Asserts': {
    'dep_type': 'gcs',
    'bucket': 'chromium-browser-clang',
    'condition': 'not llvm_force_head_revision',
    'objects': [
      {
        'object_name': 'Linux_x64/clang-android-runtime-library-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '54eef75b42ebbe3ec558ccdc31a78b3ee2ebe101561d19ad814b1aa3d857a65b',
        'size_bytes': 6355684,
        'generation': 1796398737440793,
        'condition': 'checkout_android and non_git_source',
      },
      {
        'object_name': 'Linux_x64/clang-linux-runtime-library-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'eceacafa09603bc7f22d7b2745e9bbfeda11ebc727f533ddcd3ac0cc0e0a713b',
        'size_bytes': 3168448,
        'generation': 1796398742381542,
        'condition': 'checkout_linux and not host_os == "linux"',
      },
      {
        'object_name': 'Linux_x64/clang-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'c54d5d12e62ce6086cd17101f0dad216d005cb22550dfb21a6649cb11ff26e95',
        'size_bytes': 59855752,
        'generation': 1796398734794931,
        'condition': 'host_os == "linux" and non_git_source',
      },
      {
        'object_name': 'Linux_x64/clang-tidy-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '76a35a49b7f0ae25b80df752a135882c0939d738595f47b2cceaafe1bcd65208',
        'size_bytes': 15461184,
        'generation': 1796398734877961,
        'condition': 'host_os == "linux" and checkout_clang_tidy and non_git_source',
      },
      {
        'object_name': 'Linux_x64/clangd-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'f8dc79f73151459e205e8d13c8a82d7c1ad1cb670b29694d5ce166d6ba6f0a9e',
        'size_bytes': 16011932,
        'generation': 1796398734868372,
        'condition': 'host_os == "linux" and checkout_clangd and non_git_source',
      },
      {
        'object_name': 'Linux_x64/llvm-code-coverage-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '46951074cc70e080aab9ed35124a8c6a5039307e5ed38ad2b7413e5999352d29',
        'size_bytes': 2443632,
        'generation': 1796398734984786,
        'condition': 'host_os == "linux" and checkout_clang_coverage_tools and non_git_source',
      },
      {
        'object_name': 'Linux_x64/llvmobjdump-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '71402a975a9511c18173cd195e0e54ccb026fc5a914c230ed1222fa9c9d64061',
        'size_bytes': 6054784,
        'generation': 1796398734898735,
        'condition': '((checkout_linux or checkout_mac or checkout_android) and host_os == "linux") and non_git_source',
      },
      {
        'object_name': 'Mac/clang-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '35cc9b779f4805987640ed84a6f07bc29d622ed0d56d716729c9636750c41767',
        'size_bytes': 55715892,
        'generation': 1796398744189744,
        'condition': 'host_os == "mac" and host_cpu == "x64"',
      },
      {
        'object_name': 'Mac/clang-mac-runtime-library-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'aa9129e8961244b0dc2e2e79cc8b3683871a93b2aa45c5286b181c3254967649',
        'size_bytes': 1282008,
        'generation': 1796398751704244,
        'condition': 'checkout_mac and not host_os == "mac"',
      },
      {
        'object_name': 'Mac/clang-tidy-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '2d1442b63fb724b2013e756d743d83a443d4bdc5b39f6179bd488ecd43d84aaf',
        'size_bytes': 14567644,
        'generation': 1796398744195437,
        'condition': 'host_os == "mac" and host_cpu == "x64" and checkout_clang_tidy',
      },
      {
        'object_name': 'Mac/clangd-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'cf2298bfd9ee1591100c3ddf522504454507bc310960f6f0a5a1668fa162ef6b',
        'size_bytes': 15633136,
        'generation': 1796398744240947,
        'condition': 'host_os == "mac" and host_cpu == "x64" and checkout_clangd',
      },
      {
        'object_name': 'Mac/llvm-code-coverage-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'c6e82b68d7120e305c6fdd87fdbabdf68b50323f0bc9c005f94f9e4c432b4edb',
        'size_bytes': 2323588,
        'generation': 1796398744485198,
        'condition': 'host_os == "mac" and host_cpu == "x64" and checkout_clang_coverage_tools',
      },
      {
        'object_name': 'Mac/llvmobjdump-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '7a9d9e1871648cd2eb543a974d8d6a419773b457ca7180247b22d3b581ebdf25',
        'size_bytes': 5638304,
        'generation': 1796398744324610,
        'condition': 'host_os == "mac" and host_cpu == "x64"',
      },
      {
        'object_name': 'Mac_arm64/clang-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '425800cdf82827184cef943fcbd44a0e3a927f735b692ba053f1b11404fae4d2',
        'size_bytes': 45759084,
        'generation': 1796398753746178,
        'condition': 'host_os == "mac" and host_cpu == "arm64"',
      },
      {
        'object_name': 'Mac_arm64/clang-tidy-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '5090b70dd4ef1ed7db215017b4ea354bda69539c94ea7cf7d110aac16c4112fe',
        'size_bytes': 12444892,
        'generation': 1796398753721480,
        'condition': 'host_os == "mac" and host_cpu == "arm64" and checkout_clang_tidy',
      },
      {
        'object_name': 'Mac_arm64/clangd-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '3df91043dfcbaee2ae56e17239c2e35188fae976f891b2be0500dfc10bdedae0',
        'size_bytes': 12431132,
        'generation': 1796398753731545,
        'condition': 'host_os == "mac" and host_cpu == "arm64" and checkout_clangd',
      },
      {
        'object_name': 'Mac_arm64/llvm-code-coverage-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '2d5a85789516d332ad60eab0c550e780a327a313e5b4cc8f30e0818817f7c3a1',
        'size_bytes': 1910348,
        'generation': 1796398753907449,
        'condition': 'host_os == "mac" and host_cpu == "arm64" and checkout_clang_coverage_tools',
      },
      {
        'object_name': 'Mac_arm64/llvmobjdump-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'afb3953988f8cf0787551a43ab883928d6a66e03e6a1c4d34ec9aa92d92c1bc0',
        'size_bytes': 5317416,
        'generation': 1796398753739425,
        'condition': 'host_os == "mac" and host_cpu == "arm64"',
      },
      {
        'object_name': 'Win/clang-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'b2671cbcef618e4d645d0009434707c3a7c4551b2ffc950a890b7df0b2903497',
        'size_bytes': 53629268,
        'generation': 1796398763821449,
        'condition': 'host_os == "win"',
      },
      {
        'object_name': 'Win/clang-tidy-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '3520a7fb63df84e4ba06d2c38e3e5a0fec65af6af8f14687b963e719d54ddf1f',
        'size_bytes': 15706656,
        'generation': 1796398763809966,
        'condition': 'host_os == "win" and checkout_clang_tidy',
      },
      {
        'object_name': 'Win/clang-win-runtime-library-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'b4683d0d289eb9ce9a7bfbab18d8dc95c0ec838a2369d3022ac062a443d024b8',
        'size_bytes': 2724932,
        'generation': 1796398771275861,
        'condition': 'checkout_win and not host_os == "win"',
      },
      {
        'object_name': 'Win/clangd-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': '772b12ae1d6cf034cf4a11c9c0f14ca579624469085657ffc4b06f11077c1d5a',
        'size_bytes': 16144344,
        'generation': 1796398763884329,
        'condition': 'host_os == "win" and checkout_clangd',
      },
      {
        'object_name': 'Win/llvm-code-coverage-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'd72ee28eafcc56bec8420f8e4d5dcacd23a1905ce3bb4b73eedb656412dc37f8',
        'size_bytes': 2623232,
        'generation': 1796398764358083,
        'condition': 'host_os == "win" and checkout_clang_coverage_tools',
      },
      {
        'object_name': 'Win/llvmobjdump-llvmorg-24-init-22876-g87a9299d-3.tar.xz',
        'sha256sum': 'de2113ace351dcb930a8006d494fb4df52d1e0e1e0b2855e3e86e3e4ba2df046',
        'size_bytes': 6169892,
        'generation': 1796398764056460,
        'condition': '(checkout_linux or checkout_mac or checkout_android) and host_os == "win"',
      },
    ]
  },

  'third_party/llvm-libc/src': {
    'url': Var('chromium_git') +
      '/external/github.com/llvm/llvm-project/libc.git' + '@' + Var('llvm_libc_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/modp_b64': {
    'url': Var('chromium_git') + '/chromium/src/third_party/modp_b64' +
      '@' + Var('modp_b64_revision'),
    'condition': 'not build_with_chromium',
  },

  # Googleurl recommends living at head. This is a copy of Chrome's URL parsing
  # library. It is meant to be used by QUICHE.
  #
  # Make sure to also update ./third_party/googleurl/README.chromium's
  # `Revision:` field when updating this dependency.
  'third_party/googleurl/src': {
    'url': Var('quiche_git') + '/googleurl.git' +
      '@' + Var('googleurl_revision'),  #2025-11-11
    'condition': 'not build_with_chromium',
  },

  'third_party/perfetto/src': {
    'url': Var('chromium_git') + '/external/github.com/google/perfetto.git' +
      '@' + Var('perfetto_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/rust': {
    'url': Var('chromium_git') + '/chromium/src/third_party/rust' +
      '@' + Var('rust_revision'),
    'condition': 'not build_with_chromium',
  },

  'third_party/simple_dns/src':
    Var('chromium_git') + '/external/github.com/balliegojr/simple-dns.git' +
    '@' + Var('simple_dns_revision'),

  'tools/clang': {
    'url': Var('chromium_git') + '/chromium/src/tools/clang.git' +
      '@' + Var('tools_clang_revision'),
    'condition': 'not build_with_chromium',
  },

  'tools/rust': {
    'url': Var('chromium_git') + '/chromium/src/tools/rust.git' +
      '@' + Var('tools_rust_revision'),
    'condition': 'not build_with_chromium',
  },

  'tools/protoc_wrapper': {
    'url': Var('chromium_git') + '/chromium/src/tools/protoc_wrapper.git' +
      '@' + Var('tools_protoc_wrapper_revision'),
    'condition': 'not build_with_chromium',
  },
}

hooks = [
  {
    'name': 'rust_toolchain',
    'pattern': '.',
    'condition': 'not build_with_chromium',
    'action': [ 'python3', 'tools/rust/update_rust.py' ],
  },
  {
    # Case-insensitivity for the Win SDK. Must run before win_toolchain below.
    'name': 'ciopfs_linux',
    'pattern': '.',
    'condition': 'checkout_win and host_os == "linux" and not build_with_chromium',
    'action': [ 'download_from_google_storage',
                '--no_resume',
                '--bucket', 'chromium-browser-clang/ciopfs',
                '-s', 'build/ciopfs.sha1',
    ],
  },
  {
    # Update the Windows toolchain if necessary.
    'name': 'win_toolchain',
    'pattern': '.',
    'condition': 'checkout_win and not build_with_chromium',
    'action': ['python3', 'build/vs_toolchain.py', 'update', '--force'],
  },
  # Pull dsymutil binaries using the hashes checked into the tools/clang
  # sub-repository (pinned by tools_clang_revision).
  {
    'name': 'dsymutil_mac_arm64',
    'pattern': '.',
    'condition': 'host_os == "mac" and host_cpu == "arm64" and not build_with_chromium',
    'action': [ 'download_from_google_storage',
                '--no_resume',
                '--bucket', 'chromium-browser-clang',
                # The sha1 file must be refreshed from the same chrome_version commit
                # whenever clang is rolled.
                '-s', 'tools/clang/dsymutil/bin/dsymutil.arm64.sha1',
                '-o', 'tools/clang/dsymutil/bin/dsymutil',
    ],
  },
  {
    'name': 'dsymutil_mac_x64',
    'pattern': '.',
    'condition': 'host_os == "mac" and host_cpu == "x64" and not build_with_chromium',
    'action': [ 'download_from_google_storage',
                '--no_resume',
                '--bucket', 'chromium-browser-clang',
                # The sha1 file must be refreshed from the same chrome_version commit
                # whenever clang is rolled.
                '-s', 'tools/clang/dsymutil/bin/dsymutil.x64.sha1',
                '-o', 'tools/clang/dsymutil/bin/dsymutil',
    ],
  },
  {
    # Update LASTCHANGE.
    'name': 'lastchange',
    'pattern': '.',
    'condition': 'checkout_win and not build_with_chromium',
    'action': ['python3', 'tools/lastchange.py',
               '-o', 'build/util/LASTCHANGE'],
  },
]

# This exists to allow Google Cloud Storage blobs in these DEPS to be fetched.
# Do not add any additional recursedeps entries without consulting
# mfoltz@chromium.org!
recursedeps = [
  'build',
  'buildtools',
  'third_party/instrumented_libs',
]

include_rules = [
  '+util',
  '+platform/api',
  '+platform/base',
  '+platform/test',
  '+testing/util',
  '+third_party',

  # Inter-module dependencies must be through public APIs.
  '-discovery',
  '+discovery/common',
  '+discovery/dnssd/public',
  '+discovery/mdns/public',
  '+discovery/public',

  # Don't include Abseil.
  '-third_party/abseil',
  '-absl',

  # Similar to abseil, don't include boringssl using root path.  Instead,
  # explicitly allow 'openssl' where needed.
  '-third_party/boringssl',

  # Test framework includes.
  '-third_party/googletest',
  '+gtest',
  '+gmock',

  # Can use generic Chromium buildflags.
  '+build/build_config.h',
]
