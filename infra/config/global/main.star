#!/usr/bin/env lucicfg
# Copyright 2021 The Chromium Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""
Open Screen's LUCI configuration for post-submit and pre-submit builders.
"""

load("@chromium-luci//bootstrap.star", "register_recipe_bootstrappability")
load("@chromium-luci//builder_config.star", "builder_config")
load("@chromium-luci//builders.star", "os")
load("@chromium-luci//chromium_luci.star", "chromium_luci")
load("@chromium-luci//ci.star", "ci")
load("@chromium-luci//recipe_experiments.star", "register_recipe_experiments")
load("@chromium-luci//targets.star", "targets")
load("@chromium-luci//try.star", "try_")

REPO_URL = "https://chromium.googlesource.com/openscreen"
CHROMIUM_REPO_URL = "https://chromium.googlesource.com/chromium/src"
MAC_VERSION = "Mac-15"
WINDOWS_VERSION = "Windows-10"
LINUX_VERSION = "Ubuntu-24.04"
REF = "refs/heads/main"

SISO_PROPERTY = "$build/siso"

# Use LUCI Scheduler BBv2 names and add Scheduler realms configs.
lucicfg.enable_experiment("crbug.com/1182002")

lucicfg.config(
    config_dir = "generated",
    tracked_files = [
        "builders/*/*/*",
        "builders/*/*/*/*",
        "luci/commit-queue.cfg",
        "luci/cr-buildbucket.cfg",
        "luci/luci-logdog.cfg",
        "luci/luci-milo.cfg",
        "luci/luci-scheduler.cfg",
        "luci/project.cfg",
        "luci/realms.cfg",
    ],
    fail_on_warnings = True,
)

luci.project(
    name = "openscreen",
    config_dir = "luci",
    milo = "luci-milo.appspot.com",
    buildbucket = "cr-buildbucket.appspot.com",
    logdog = "luci-logdog.appspot.com",
    swarming = "chromium-swarm.appspot.com",
    scheduler = "luci-scheduler.appspot.com",
    acls = [
        acl.entry(
            roles = [
                acl.BUILDBUCKET_READER,
                acl.SCHEDULER_READER,
                acl.PROJECT_CONFIGS_READER,
                acl.LOGDOG_READER,
            ],
            groups = "all",
        ),
        acl.entry(
            roles = acl.SCHEDULER_OWNER,
            groups = "project-openscreen-admins",
        ),
        acl.entry(
            roles = acl.LOGDOG_WRITER,
            groups = "luci-logdog-chromium-writers",
        ),
        acl.entry(
            roles = acl.CQ_COMMITTER,
            groups = [
                "project-openscreen-committers",
                "service-account-recipe-roller",
            ],
        ),
        acl.entry(
            roles = acl.CQ_DRY_RUNNER,
            groups = "project-openscreen-tryjob-access",
        ),
    ],
)

chromium_luci.configure_project(
    name = "openscreen",
    config_dir = "generated",
    is_main = True,
    platforms = {},
    relative_path = "third_party/openscreen/src",
)

chromium_luci.configure_per_builder_outputs(
    root_dir = "builders",
)

chromium_luci.configure_builders(
    builder_group_reuse_bucket_allowlist = ["try"],
    os_dimension_overrides = {},
)

chromium_luci.configure_builder_health_indicators(
    unhealthy_period_days = 7,
    pending_time_p50_min = 20,
)

chromium_luci.configure_ci(
    test_results_bq_dataset_name = "chromium",
)

chromium_luci.configure_try(
    test_results_bq_dataset_name = "chromium",
)

chromium_luci.configure_recipe_experiments(
    # Standalone Open Screen builders still call luci.builder() directly.
    require_builder_wrappers = False,
)

exec("@chromium-targets//declarations.star")

luci.milo(
    logo = (
        "https://storage.googleapis.com/chrome-infra-public/logo/" +
        "openscreen-logo.png"
    ),
)

luci.logdog(gs_bucket = "chromium-luci-logdog")

# Gitiles pollers are used for triggering CI builders.
luci.gitiles_poller(
    name = "main-gitiles-trigger",
    bucket = "ci",
    repo = REPO_URL,
)
luci.gitiles_poller(
    name = "chromium-trigger",
    bucket = "ci",
    repo = CHROMIUM_REPO_URL,
)

# Whereas tryjob verifiers are used for triggering try builders.
luci.cq_group(
    name = "openscreen-build-config",
    watch = cq.refset(
        repo = REPO_URL,
        refs = ["refs/heads/.+"],
    ),
)
luci.cq(status_host = "chromium-cq-status.appspot.com")

luci.bucket(
    name = "try",
    acls = [
        acl.entry(
            roles = [acl.BUILDBUCKET_TRIGGERER, acl.CQ_COMMITTER],
            groups = [
                "project-openscreen-tryjob-access",
                "service-account-cq",
            ],
        ),
    ],
    bindings = [
        # Allow try builders to create ResultDB invocations, e.g. when the
        # chromium recipe runs `rdb stream -new` for local gtest steps.
        luci.binding(
            roles = "role/resultdb.invocationCreator",
            users = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        ),
    ],
)
luci.bucket(
    name = "try.shadow",
    shadows = "try",
    constraints = luci.bucket_constraints(
        pools = ["luci.flex.try"],
        service_accounts = [
            "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        ],
    ),
    bindings = [
        # For led permissions.
        luci.binding(
            roles = "role/buildbucket.creator",
            groups = [
                "mdb/chrome-build-access-sphinx",
                "project-openscreen-tryjob-access",
            ],
        ),
        # Allow led runs in try.shadow to create ResultDB invocations for
        # local gtest steps.
        luci.binding(
            roles = "role/resultdb.invocationCreator",
            users = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        ),
    ],
    dynamic = True,
)
luci.bucket(
    name = "ci",
    acls = [
        acl.entry(
            roles = [acl.BUILDBUCKET_TRIGGERER],
            users = "luci-scheduler@appspot.gserviceaccount.com",
        ),
    ],
    bindings = [
        # Allow CI builders to create ResultDB invocations, e.g. when the
        # chromium recipe runs `rdb stream -new` for local gtest steps.
        luci.binding(
            roles = "role/resultdb.invocationCreator",
            users = "openscreen-ci-builder@chops-service-accounts.iam.gserviceaccount.com",
        ),
    ],
)
luci.bucket(
    name = "ci.shadow",
    shadows = "ci",
    constraints = luci.bucket_constraints(
        pools = ["luci.flex.try"],
        service_accounts = [
            "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        ],
    ),
    bindings = [
        # For led permissions.
        luci.binding(
            roles = "role/buildbucket.creator",
            groups = [
                "mdb/chrome-build-access-sphinx",
                "project-openscreen-committers",
            ],
        ),
        # Allow led runs in ci.shadow to create ResultDB invocations for
        # local gtest steps (CI builders use the try service account in
        # shadow builds).
        luci.binding(
            roles = "role/resultdb.invocationCreator",
            users = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        ),
    ],
    dynamic = True,
)

luci.console_view(
    name = "ci",
    title = "OpenScreen CI Builders",
    repo = REPO_URL,
)
luci.console_view(
    name = "try",
    title = "OpenScreen Try Builders",
    repo = REPO_URL,
)

_siso = struct(
    project = struct(
        DEFAULT_TRUSTED = "rbe-chromium-trusted",
        DEFAULT_UNTRUSTED = "rbe-chromium-untrusted",
    ),
)

def assemble_gn_args(args):
    """Assembles a list of GN argument strings from a dictionary.

    Args:
      args: A dictionary of GN argument names and values.

    Returns:
      A list of "key=value" strings formatted for GN.
    """
    gn_args_list = []
    for k in sorted(args.keys()):
        v = args[k]
        if type(v) == "bool":
            gn_args_list.append("{}={}".format(k, "true" if v else "false"))
        elif type(v) == "string":
            v_stripped = v.strip('"')
            if v_stripped.lower() in ("true", "false"):
                gn_args_list.append("{}={}".format(k, v_stripped.lower()))
            else:
                gn_args_list.append('{}="{}"'.format(k, v_stripped))
        else:
            gn_args_list.append("{}={}".format(k, v))
    return gn_args_list

DEFAULT_BUILD_TARGETS = [
    "gn_all",
    "openscreen_unittests",
    "e2e_tests",
    "fuzzer_tests_all",
    "cast_sender",
    "cast_receiver",
]

def get_properties(
        target_cpu,
        is_debug = True,
        is_asan = False,
        is_tsan = False,
        is_msan = False,
        use_clang_coverage = False,
        cast_receiver = False,
        chromium = False,
        is_presubmit = False,
        is_component_build = None,
        is_ci = None,
        build_targets = DEFAULT_BUILD_TARGETS):
    """Property generator method, used to configure the build system.

    Args:
      target_cpu: the target CPU. May differ from current_cpu or host_cpu
        if cross compiling.
      is_debug: if False, the build mode is release instead of debug.
      is_asan: if True, this is an address sanitizer build.
      is_msan: if True, this is a memory sanitizer build.
      is_tsan: if True, this is a thread sanitizer build.
      use_clang_coverage: if True, this is a code coverage build.
      cast_receiver: if True, this build should include the cast standalone
        sender and receiver binaries.
      chromium: if True, the build is for use in an embedder, such as Chrome.
      is_presubmit: if True, this is a presubmit run.
      is_component_build: if set, enables or disables component builds.
      is_ci: If set, it adds is_ci flag to the properties.
      build_targets: A list of build targets to compile with ninja.

    Returns:
        A collection of properties for the build system.
    """
    properties = {
        "$recipe_engine/swarming": {
            "server": "https://chromium-swarm.appspot.com",
        },
        "target_cpu": target_cpu,
    }

    if is_ci:
        properties["is_ci"] = is_ci

    if chromium:
        properties["builder_group"] = "client.openscreen.chromium"
        properties["clang_use_chrome_plugins"] = True
        properties[SISO_PROPERTY] = {
            "configs": ["builder"],
            "enable_cloud_monitoring": True,
            "enable_cloud_profiler": True,
            "enable_cloud_trace": True,
            "project": _siso.project.DEFAULT_UNTRUSTED,
        }
        return properties

    if is_presubmit:
        properties["clang_use_chrome_plugins"] = False
        properties["repo_name"] = "openscreen"
        properties["runhooks"] = "true"
        return properties

    if build_targets != None:
        properties["build_targets"] = build_targets

    # Open Screen standalone builders pass GN arguments as a list of strings.
    gn_args_dict = {
        "clang_use_chrome_plugins": False,
        "target_cpu": target_cpu,
    }
    if not is_debug:
        gn_args_dict["is_debug"] = False
    if is_asan:
        gn_args_dict["is_asan"] = True
        properties["is_asan"] = True
    if is_msan:
        gn_args_dict["is_msan"] = True
    if is_tsan:
        gn_args_dict["is_tsan"] = True
    if use_clang_coverage:
        gn_args_dict["use_clang_coverage"] = True
        properties["use_clang_coverage"] = True
        if not is_ci:
            gn_args_dict["coverage_instrumentation_input_file"] = "//.code-coverage/files_to_instrument.txt"
    if cast_receiver:
        # TODO(crbug.com/337080120): enable receiver-side dependencies.
        # gn_args_dict["have_ffmpeg"] = True
        # gn_args_dict["have_libsdl2"] = True
        gn_args_dict["have_libopus"] = True
        gn_args_dict["have_libvpx"] = True

    if is_component_build != None:
        gn_args_dict["is_component_build"] = is_component_build

    properties["gn_args"] = assemble_gn_args(gn_args_dict)

    return properties

# The `openscreen` recipe lives in this repository, under //infra/recipes, and
# is bundled from it. The `chromium` and `run_presubmit` recipes are still in
# chromium/tools/build.
OPENSCREEN_RECIPE_BUNDLE = "infra/recipe_bundles/chromium.googlesource.com/openscreen"
TOOLS_BUILD_RECIPE_BUNDLE = "infra/recipe_bundles/chromium.googlesource.com/chromium/tools/build"

def _recipe_bundle(recipe_id):
    """Returns the CIPD package of the recipe bundle containing `recipe_id`."""
    if recipe_id == "openscreen":
        return OPENSCREEN_RECIPE_BUNDLE
    return TOOLS_BUILD_RECIPE_BUNDLE

def builder(builder_type, name, os, cpu, properties):
    """Defines a builder.

    Args:
      builder_type: "ci" or "try".
      name: name of the builder to define.
      os: the target operating system.
      cpu: the target architecture, such as "arm64."
      properties: configuration to be passed to GN.
    """
    recipe_id = "openscreen"
    if properties:
        if "builder_group" in properties:
            recipe_id = "chromium"
        elif "runhooks" in properties:
            recipe_id = "run_presubmit"

    caches = []
    if os == MAC_VERSION:
        caches.append(swarming.cache("osx_sdk"))

    triggers = None
    shadow_service_account = None
    shadow_pool = None
    shadow_properties = None
    if builder_type == "ci":
        triggers = [
            (
                "chromium-trigger" if recipe_id == "chromium" else "main-gitiles-trigger"
            ),
        ]
        shadow_service_account = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com"
        shadow_pool = "luci.flex.try"
        shadow_properties = {"is_ci": False}

    luci.builder(
        name = name,
        bucket = builder_type,
        executable = luci.recipe(
            name = recipe_id,
            recipe = recipe_id,
            cipd_package = _recipe_bundle(recipe_id),
            cipd_version = "refs/heads/main",
            use_bbagent = True,
        ),
        dimensions = {
            "pool": "luci.flex." + builder_type,
            "os": os,
            "cpu": cpu,
        },
        caches = caches,
        properties = properties,
        resultdb_settings = resultdb.settings(enable = True),
        service_account = "openscreen-{}-builder@chops-service-accounts.iam.gserviceaccount.com".format(
            builder_type,
        ),
        shadow_service_account = shadow_service_account,
        shadow_pool = shadow_pool,
        shadow_properties = shadow_properties,
        triggered_by = triggers,
    )

    # CI jobs get triggered by |triggers|, try jobs get triggered by the commit
    # queue instead.
    if builder_type == "try":
        # We mark some bots as experimental to not block the build.
        experiment_percentage = None
        if name in [
            "linux_arm64",
            "linux_arm64_cast_receiver",
            "win_x64",
            "chromium_mac_arm64",
            "chromium_win_x64",
        ]:
            experiment_percentage = 100

        luci.cq_tryjob_verifier(
            builder = "try/" + name,
            cq_group = "openscreen-build-config",
            experiment_percentage = experiment_percentage,
        )

    luci.console_view_entry(
        builder = "{}/{}".format(builder_type, name),
        console_view = builder_type,
        category = "{}|{}".format(os, cpu),
        short_name = name,
    )

def ci_builder(name, os, cpu, properties):
    """Defines a post submit builder.

    Args:
     name: name of the builder to define.
     os: the target operating system.
     cpu: the target central processing unit.
     properties: configuration to be passed to GN.
    """
    builder("ci", name, os, cpu, properties)

def try_builder(name, os, cpu, properties):
    """Defines a pre submit builder.

    Args:
      name: name of the builder to define.
      os: the target operating system.
      cpu: the target central processing unit.
      properties: configuration to be passed to GN.
    """
    builder("try", name, os, cpu, properties)

def try_and_ci_builders(name, os, cpu, properties):
    """Defines a similarly configured try and ci builder pair.

    Args:
      name: name of the builder to define.
      os: the target operating system.
      cpu: the target central processing unit.
      properties: configuration to be passed to GN.
    """
    try_builder(name, os, cpu, properties)

    ci_properties = dict(properties)
    ci_properties["is_ci"] = True
    if SISO_PROPERTY in ci_properties:
        ci_properties[SISO_PROPERTY] = dict(ci_properties[SISO_PROPERTY])
        ci_properties[SISO_PROPERTY]["project"] = _siso.project.DEFAULT_TRUSTED
    ci_builder(name, os, cpu, ci_properties)

# BUILDER CONFIGURATIONS
# Follow the pattern: <platform>_<arch>
# For builders other than the generic debug config, use <platform>_<arch>_<config>
# For Chromium builders, use chromium_<platform>_<arch>_<config>

try_builder(
    "openscreen_presubmit",
    LINUX_VERSION,
    "x86-64",
    get_properties("x64", is_presubmit = True, is_debug = False),
)
try_and_ci_builders(
    "linux_arm64_cast_receiver",
    LINUX_VERSION,
    # This bot relies on cross-compilation.
    "x86-64",
    get_properties("arm64", cast_receiver = True, is_component_build = False),
)
try_builder(
    "linux_x64",
    LINUX_VERSION,
    "x86-64",
    get_properties(
        "x64",
        is_asan = True,
        # TODO(crbug.com/155812080): Re-enable once recipe CL 8351276 lands.
        use_clang_coverage = False,
        is_ci = False,
    ),
)
ci_builder(
    "linux_x64",
    LINUX_VERSION,
    "x86-64",
    get_properties(
        "x64",
        is_asan = True,
        use_clang_coverage = True,
        is_ci = True,
    ),
)
try_and_ci_builders(
    "linux_x64_msan_rel",
    LINUX_VERSION,
    "x86-64",
    get_properties("x64", is_debug = False, is_msan = True),
)
try_and_ci_builders(
    "linux_x64_tsan_rel",
    LINUX_VERSION,
    "x86-64",
    get_properties("x64", is_debug = False, is_tsan = True),
)
try_and_ci_builders(
    "linux_arm64",
    LINUX_VERSION,
    # This bot relies on cross-compilation.
    "x86-64",
    get_properties("arm64", is_component_build = False),
)
try_and_ci_builders("mac_arm64", MAC_VERSION, "arm64", get_properties("arm64"))
try_and_ci_builders(
    "win_x64",
    WINDOWS_VERSION,
    "x86-64",
    get_properties("x64", build_targets = ["gn_all"]),
)
luci.recipe(
    name = "recipe:chromium",
    recipe = "chromium",
    cipd_package = TOOLS_BUILD_RECIPE_BUNDLE,
    cipd_version = "refs/heads/main",
    use_bbagent = True,
)
register_recipe_bootstrappability("recipe:chromium", False)
register_recipe_experiments("recipe:chromium", {})

def chromium_try_and_ci_builders(
        name,
        description_html,
        os_dim,
        cpu_dim,
        target_platform,
        caches = [],
        experiment_percentage = None,
        targets_config = None):
    """Defines a Chromium-recipe CI and Try builder pair with Starlark targets."""
    common_kwargs = dict(
        name = name,
        description_html = description_html,
        contact_team_email = "openscreen-eng@google.com",
        executable = "recipe:chromium",
        bootstrap = False,
        builderless = None,
        auto_builder_dimension = False,
        ssd = None,
        os = os_dim,
        cpu = cpu_dim,
        caches = caches,
        siso_configs = ["builder"],
        siso_enable_cloud_monitoring = True,
        siso_enable_cloud_trace = True,
        siso_profile_mode = "cloud",
        siso_remote_jobs = None,
        targets_settings = targets.settings(
            use_swarming = False,
        ),
    )

    ci.builder(
        bucket = "ci",
        pool = "luci.flex.ci",
        shadow_pool = "luci.flex.try",
        builder_group = "client.openscreen.chromium",
        service_account = "openscreen-ci-builder@chops-service-accounts.iam.gserviceaccount.com",
        shadow_service_account = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        siso_project = _siso.project.DEFAULT_TRUSTED,
        shadow_siso_project = _siso.project.DEFAULT_UNTRUSTED,
        triggered_by = ["chromium-trigger"],
        builder_spec = builder_config.builder_spec(
            gclient_config = builder_config.gclient_config(
                config = "chromium",
                apply_configs = ["openscreen_tot"],
            ),
            chromium_config = builder_config.chromium_config(
                config = "chromium",
                apply_configs = ["mb"],
                build_config = builder_config.build_config.DEBUG,
                target_bits = 64,
                target_platform = target_platform,
            ),
        ),
        targets = targets_config,
        console_view_entry = None,
        **common_kwargs
    )

    try_.builder(
        bucket = "try",
        pool = "luci.flex.try",
        builder_group = "client.openscreen.chromium",
        service_account = "openscreen-try-builder@chops-service-accounts.iam.gserviceaccount.com",
        siso_project = _siso.project.DEFAULT_UNTRUSTED,
        mirrors = ["ci/" + name],
        cq_group = "openscreen-build-config",
        check_for_flakiness = False,
        cq_settings = try_.cq_settings(
            on_default_cq = True,
            add_default_filters = False,
            add_default_disable_reuse_footers = False,
            experiment_percentage = experiment_percentage,
        ),
        list_view = None,
        console_view_entry = None,
        **common_kwargs
    )

    for builder_type in ("ci", "try"):
        luci.console_view_entry(
            builder = "{}/{}".format(builder_type, name),
            console_view = builder_type,
            category = "{}|{}".format(os_dim.get_dimension(None, None), cpu_dim),
            short_name = name,
        )

_CHROMIUM_BASE_TARGETS = targets.bundle(
    targets = [
        "openscreen_chromium_gtests",
    ],
    additional_compile_targets = [
        "chrome/browser/media/router",
        "chrome/browser/media/router:unittests",
    ],
)

chromium_try_and_ci_builders(
    name = "chromium_linux_x64",
    description_html = "Builds and tests Chromium ToT with Open Screen ToT on Linux x64.",
    os_dim = os.LINUX_NOBLE,
    cpu_dim = "x86-64",
    target_platform = builder_config.target_platform.LINUX,
    targets_config = _CHROMIUM_BASE_TARGETS,
)

chromium_try_and_ci_builders(
    name = "chromium_mac_arm64",
    description_html = "Builds and tests Chromium ToT with Open Screen ToT on Mac arm64.",
    os_dim = os.MAC_15,
    cpu_dim = "arm64",
    target_platform = builder_config.target_platform.MAC,
    caches = [swarming.cache("osx_sdk")],
    experiment_percentage = 100,
    targets_config = _CHROMIUM_BASE_TARGETS,
)

chromium_try_and_ci_builders(
    name = "chromium_win_x64",
    description_html = "Builds and tests Chromium ToT with Open Screen ToT on Windows x64.",
    os_dim = os.WINDOWS_10,
    cpu_dim = "x86-64",
    target_platform = builder_config.target_platform.WIN,
    experiment_percentage = 100,
    targets_config = targets.bundle(
        targets = _CHROMIUM_BASE_TARGETS,
        per_test_modifications = {
            "openscreen_unittests": targets.remove(
                reason = "openscreen_unittests is not supported on Windows",
            ),
        },
    ),
)
