#pragma once

#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief A mapping from abstract package names to their selected concrete
 *        implementations.
 *
 * Each key is the name of an abstract package (e.g. "blas", "lapack", "mpi"),
 * and the corresponding value is the concrete implementation chosen for it
 * during dependency resolution (e.g. "mkl", "openblas", "openmpi").  An entry
 * exists only for abstract packages that were actually encountered while
 * traversing the dependency graph.
 *
 * Selections are made either interactively from a mutually-exclusive list or
 * automatically via the heuristics advisor. In interactive mode, selecting no
 * implementation also uses the advisor default.
 *
 * @see resolve_dependencies()
 * @see advise()
 */
using AbstractPackageSelections = std::unordered_map<std::string, std::string>;

/**
 * @brief Enabled-state overrides chosen by the interactive user-config UI.
 *
 * The outer key is a concrete package name and the inner key is a build-option
 * name.  Every option shown by the interactive checklist is recorded, including
 * unchecked options, so generated YAML can override both true and false recipe
 * defaults consistently.
 */
using InteractiveOptionSelections =
    std::unordered_map<std::string, std::unordered_map<std::string, bool>>;

/**
 * @brief The complete result of dependency resolution for one or more target
 *        packages.
 *
 * Replaces the legacy nested-pair representation with named fields so that
 * callers can write @c result.all_packages instead of @c result.first.first.
 */
struct DependencyResolution {
    /**
     * @brief All resolved packages (including system-level packages such as
     *        PackageType::System, PackageType::Compiler, or PackageType::MPI)
     *        in dependent-before-dependency order.
     *
     * This is the reverse of a standard topological order: a package that
     * depends on others appears earlier in the list than its dependencies.
     */
    std::vector<std::string> all_packages;

    /**
     * @brief The subset of @ref all_packages that excludes PackageType::System,
     *        preserving the same relative ordering. Compilers and vendor SDKs
     *        remain eligible for installation or reuse.
     */
    std::vector<std::string> buildable_packages;

    /**
     * @brief Maps every abstract package encountered during resolution to the
     *        concrete implementation that was chosen for it.
     */
    AbstractPackageSelections abstract_packages;

    /**
     * @brief Maps package name to the globally resolved version for packages
     *        with dependency constraints or explicit root-version overrides.
     *
     * Constraints from every incoming dependency edge are combined before the
     * final graph is built. Packages without constraints or overrides are not
     * present in this map; callers should fall back to "latest" for those.
     */
    std::unordered_map<std::string, std::string> package_versions;
};

/**
 * @brief Resolve the full dependency graph for one or more target packages.
 *
 * Compatible latest recipes and explicit version overrides are checked in one
 * graph traversal. Conflicts or alternative release preferences fall back to
 * backtracking; each candidate contributes only its own recipe constraints.
 *
 * Starting from the given target packages, this function drives the core
 * resolution pipeline:
 *
 *   1. **Version resolution** -- Dependency discovery aggregates constraints
 *      from every incoming edge. Discovery repeats when a selected version
 *      changes so version-specific recipes and their transitive constraints
 *      reach a stable result.
 *
 *   2. **Adjacency-list construction** -- The graph is rebuilt using the
 *      globally resolved package versions. Optional (conditional) dependencies
 *      are handled according to the @p interactive flag (see below).
 *      Interactive discovery groups configurable options by the optional
 *      package they require before asking for option states.
 *
 *   3. **Abstract-package resolution** -- If a package's type is
 *      PackageType::Abstract, a concrete implementation must be selected.
 *      In interactive mode the implementation selector is shown after optional
 *      packages and their build options have been processed. In
 *      non-interactive mode the heuristics advisor (advise()) is consulted
 *      directly. The chosen implementation is then resolved in the same
 *      manner. Abstract packages that are
 *      System packages and MPI packages **not** among the initial targets are
 *      treated as leaf nodes (their transitive dependencies are not traversed).
 *      Compiler dependencies include their build prerequisites.
 *
 *   4. **Topological sort** -- The resulting concrete adjacency list is
 *      topologically sorted via topological_sort() and then **reversed** so
 *      that dependents appear before their dependencies (a "dependent-before-
 *      dependency" order).
 *
 *   5. **System-package filtering** -- Packages whose type is
 *      PackageType::System are identified and a second list containing only
 *      non-system packages is produced, preserving the original order.
 *
 * @param package_names  A vector of package names whose dependency graphs
 *                       should be resolved.  Each name must correspond to a
 *                       valid package recipe in the database (by name at the
 *                       "latest" version).  If the vector is empty, a default-
 *                       constructed DependencyResolution is returned (both
 *                       vectors and the map are empty).
 * @param interactive    Controls how abstract-package implementations and
 *                       optional dependencies are selected:
 *                       - **true**  -- The function reads from stdin. It
 *                           presents one grouped build-option checklist per
 *                           optional package and includes that package whenever
 *                           at least one requiring option is enabled. It then
 *                           presents mutually-exclusive abstract implementation
 *                           lists. An empty implementation selection uses the
 *                           advisor default.
 *                       - **false** -- Implementations are chosen automatically
 *                           by calling the heuristics advisor (advise()). Every
 *                           optional dependency with an available recipe is
 *                           included so its configuration remains editable;
 *                           unavailable optional dependencies are skipped.
 *
 * @return A DependencyResolution containing:
 *         - **all_packages**       -- All resolved packages (including system
 *           packages) in dependent-before-dependency order.
 *         - **buildable_packages** -- The subset of non-system packages from
 *           the above list, preserving the same relative ordering.
 *         - **abstract_packages**  -- The map of abstract package name to
 *           chosen concrete implementation for every abstract package
 *           encountered.
 *
 * @note **Ordering semantics.**  The returned package lists use the legacy
 *       resolver's "dependent-before-dependency" convention: a package that
 *       depends on others appears earlier in the list than its dependencies.
 *       This is the reverse of a standard topological order and matches the
 *       ordering expected by downstream consumers of the resolution result.
 *
 * @note **Leaf-node shortcut.**  MPI packages that are not in the
 *       original set of targets are inserted as leaf nodes: their adjacency-
 *       list entry is set to an empty vector and their transitive dependencies
 *       are not explored.  This prevents the resolver from descending into
 *       MPI stacks that are assumed to be pre-installed. Compiler dependencies
 *       are traversed so missing compilers can be built.
 *
 * @warning The function **terminates the program** (via the ERROR macro and
 *          exit(EXIT_FAILURE)) if:
 *          - a package name does not exist in the database,
 *          - an abstract package has no valid implementation according to the
 *            heuristics advisor (non-interactive mode),
 *          - the chosen concrete package itself cannot be found in the database,
 *          - stdin input fails (EOF or read error) during interactive mode.
 *
 * @see get_optional_dependencies()    Collects conditional dependencies.
 * @see topological_sort()             Produces the initial topological order.
 * @see advise()                       Heuristics-based implementation picker.
 * @see PackageType                    Enum whose values drive traversal policy
 *                                     (System, Compiler, MPI, Abstract, ...).
 * @see get_db_config()                Database lookup backing the resolution.
 */
DependencyResolution resolve_dependencies(const std::vector<std::string>& package_names,
                                          bool interactive);

/**
 * @brief Resolve dependencies and return interactive build-option decisions.
 *
 * This overload is intended for user-configuration generation.  Its dependency
 * result is identical to the two-argument overload, while @p option_selections
 * receives the option states chosen after optional-package discovery.  The map
 * is cleared before resolution.  In non-interactive mode it remains empty.
 *
 * @param package_names       Top-level package names to resolve.
 * @param interactive         Whether to run the terminal selection workflow.
 * @param option_selections   Output map for package/option enabled states. May
 *                            be @c nullptr when the caller does not need them.
 */
DependencyResolution resolve_dependencies(const std::vector<std::string>& package_names,
                                          bool interactive,
                                          InteractiveOptionSelections* option_selections);

/**
 * @brief Resolve dependencies with version overrides for root or transitive packages.
 *
 * Behaves identically to the three-argument overload, except that
 * packages listed in @p version_overrides are resolved at the given version
 * instead of "latest".  This allows command-line overrides like
 * ``conquest.version=1.4`` to influence dependency resolution from the start,
 * so that the correct recipe (e.g. ``1.4-1.4.yaml``) and its dependency
 * constraints are used when resolving transitive dependencies.
 *
 * @param package_names       Top-level package names to resolve.
 * @param interactive         Whether to run the terminal selection workflow.
 * @param option_selections   Output map for package/option enabled states. May
 *                            be @c nullptr when the caller does not need them.
 * @param version_overrides   Maps package name → version string for selected
 *                            packages whose version should differ from
 *                            "latest".
 */
DependencyResolution resolve_dependencies(
    const std::vector<std::string>& package_names, bool interactive,
    InteractiveOptionSelections* option_selections,
    const std::unordered_map<std::string, std::string>& version_overrides);

/**
 * @brief Resolve with explicit abstract implementations, validated against each interface.
 * Selections are local to this resolution; architecture advice remains unchanged.
 */
DependencyResolution resolve_dependencies(
    const std::vector<std::string>& package_names, bool interactive,
    InteractiveOptionSelections* option_selections,
    const std::unordered_map<std::string, std::string>& version_overrides,
    const AbstractPackageSelections& implementations);
