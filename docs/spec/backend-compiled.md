Title: Compiled Backends

If you have a C or C++ binding for your package system then
you can use a compiled backend, which is more efficient than
using helpers as described below.
You can include the headers in the backend (with extra
libraries) and then just write the simple code to interface
with the methods of PackageKit.
A C example can be found in `backends/box` and a
C++ example in `backends/apt`.

You will have to use threading if your backend does not support async
operation as requests have to return immediately.
This is very important. Do any significant processing in a thread, and
certainly don't return package results without creating a thread.
By keeping the backends async we can make sure that there is no blocking
which means the command line and UI do not freeze.

## Adding repositories

A backend that advertises `PK_ROLE_ENUM_REPO_INSTALL` adds a repository which
the daemon read from a [repository file](repository-files.html). The daemon
does all the work that does not depend on the package manager: it parses the
file, selects the section for the running system, replaces variables and
validates every value. `pk_backend_repo_spec_new()` unpacks the parameters of
the job into a `PkBackendRepoSpec` with the ID, the name, the vendor, the URL,
the signing keys and the options that are specific to the backend.

What is left for the backend:

- Refuse the job with `PK_ERROR_ENUM_REPO_ALREADY_EXISTS` if a repository with
  the same ID, the same configuration file or the same location exists. Never
  replace anything.
- Validate the keys with the tools of the package manager, and check the
  options the backend knows. Unknown options are ignored.
- Write the configuration with signature checks enabled. Create files under a
  temporary name and move them into place without overwriting.
- Refresh the new repository, and only that one. If its metadata was fetched
  and then rejected, for instance because its signature does not match the
  keys, remove what was written and fail. If the refresh failed for a reason
  that may go away, like a network problem, keep the repository and fail with
  `PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED`.
- Report the repository under the given ID in `GetRepoList`, and accept that
  ID in `RepoEnable` and `RepoRemove`.

A new backend also needs an entry in the table of backends in
`lib/pk-repo-file-private.c`, which lists the keys of its sections that the
daemon checks itself. Any other key of a section is passed on to the backend
as it is. Without an entry, no section of a repository file is selected for
the backend.
