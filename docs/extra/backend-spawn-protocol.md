Title: Spawned Backend Protocol

This is the protocol between `packagekitd` and a *spawned backend*: a helper
program, in any language, that implements the package management operations
for a distribution. It is the reference for the daemon's generic `spawn`
module, for the `packagekit_backend` Python library, and for helpers written
without that library.

## 1. Overview

- The daemon runs one helper process per backend, started when the
  backend is loaded, stopped after an idle period, restarted on demand.
- Messages are JSON Lines over a Unix stream socket on file descriptor 3.
- The helper's stdout and stderr are treated as log streams
- Every transaction is a job: the daemon sends `run`, the helper emits
  events for it and ends it with `finished`. Only one job runs at a time
  (but every message carries a job id so a later version may allow concurrency).

## 2. Process model

### 2.1 Manifest

A spawned backend is a directory `$libdir/packagekit/backends/<name>/`
holding its helper and a keyfile manifest `backend.conf`. `<name>` is the
backend name used in `DefaultBackend=`. If no `libpk_backend_<name>.so`
exists but the manifest does, the daemon loads its `spawn` module for it.

```ini
[Backend]
# Helper, relative to this directory or absolute. Required.
Exec=my-backend.py
# Send SIGKILL if the helper ignores SIGTERM. Default: false.
AllowSigkill=false
```

Author, Summary, Roles, filters, groups, MIME types and transaction flags are reported by the helper in `hello`.

### 2.2 Starting the helper

The helper runs with no arguments, stdin on `/dev/null`, the daemon end of
an `AF_UNIX`/`SOCK_STREAM` socket pair kept with `O_CLOEXEC` and the other
end on fd 3, and this environment:

| Variable                 | Value                                                                           |
|--------------------------|---------------------------------------------------------------------------------|
| `PK_BACKEND_PROTOCOL_FD` | `3`. Read this, so a helper can be run by hand with the protocol on another fd. |
| `PYTHONPATH`             | `$libdir/packagekit/python`, where `packagekit_backend` is installed.           |
| `PATH`                   | The daemon's `PATH`, or `/usr/bin:/bin` if unset.                               |

### 2.3 Handshake

After starting the helper the daemon sends `hello` and waits for the
helper's `hello` event. If none arrives within **10 seconds**, or the
protocol version does not match, the helper is terminated and the backend
fails to load. The handshake also follows every restart.

### 2.4 Idle exit

After `BackendShutdownTimeout` seconds without a job (default 10 seconds),
the daemon sends `exit`. A helper still alive 5 seconds later gets `SIGTERM`,
then `SIGKILL` if allowed. The next job starts a fresh helper.

### 2.5 Exit status

The helper should only ever exit after `exit`, with status 0. Anything else
is a failure that should never happen:

- Exiting during a job finishes the job with `internal-error` (naming the
  exit status or signal) unless the helper already sent `error`; a helper
  killed by the daemon's own signals finishes the job with `process-kill`.
- Exiting while idle, including with a non-zero status after `exit`, is
  logged as a warning.

## 3. Message format

- One JSON object per line, UTF-8, `\n`-terminated, at most **16 MiB**.
- Requests (daemon → helper) have `op`; events (helper → daemon) have `ev`.
- Messages about a job carry `job`, an opaque string chosen by the daemon
  and unique for the lifetime of the helper process.
- Enum values are the strings from `lib/pk-enum.c` (`"search-name"`, `"installed"`,
  `"~devel"`, `"allow-untrusted"`, ...). Unknown sizes are `null`.
- Receivers ignore unknown keys.
- From the helper, a line that is not a JSON object with `ev`, or a known
  event with a missing or mistyped field or an unknown enum value, is a
  **fatal protocol error**: the daemon fails the running job with
  `internal-error` and terminates the helper. An unknown `ev` is logged and
  ignored, as is an event for a job that is not the running one.
- A helper that gets an invalid line from the daemon should exit with a
  message on stderr. An unknown `op` with a job id is answered with
  `error` `not-supported` and `finished`; without one it is ignored.

## 4. Requests

### 4.1 `hello`

```json
{"op":"hello","protocol":1,"daemon_version":"2.0.0"}
```

### 4.2 `run`

```json
{"op":"run","job":"42","role":"search-name",
 "filters":["installed","~devel"],"values":["power manager"],
 "ctx":{"locale":"de_DE.UTF-8","uid":1000,"background":false,
        "interactive":true,"cache_age":86400,
        "proxy":{"http":"http://proxy.example.org:3128","no_proxy":"localhost"},
        "accepted_eulas":["vendor-eula-1"]}}
```

| Field     | Type            | Meaning                                                  |
|-----------|-----------------|----------------------------------------------------------|
| `job`     | string          | Echoed on every event of this job.                       |
| `role`    | string          | `enum_role`.                                             |
| `filters` | array of string | `enum_filter`, only for roles that take filters.         |
| `flags`   | array of string | `enum_transaction_flag`, only for roles that take flags. |
| `ctx`     | object          | Context, always present, fields below.                   |

| `ctx` field              | Type            | Meaning                                                                                                           |
|--------------------------|-----------------|-------------------------------------------------------------------------------------------------------------------|
| `locale`                 | string          | Client locale, e.g. `"C"`.                                                                                        |
| `uid`                    | integer         | Client's Unix user id.                                                                                            |
| `background`             | boolean         | Low-priority transaction. The daemon already lowered the helper's priority if it started it for a background job. |
| `interactive`            | boolean         | A user can answer questions.                                                                                      |
| `cache_age`              | integer or null | Maximum metadata age in seconds, `null` for no limit.                                                             |
| `proxy`                  | object          | Keys `http`, `https`, `ftp`, `socks`, `no_proxy`, `pac`; absent means unset.                                      |
| `accepted_eulas`         | array of string | EULA ids the user has accepted.                                                                                   |

Role-specific fields (package ids are `name;version;arch;origin;data`):

| Role                                                                                       | Fields                                                                 |
|--------------------------------------------------------------------------------------------|------------------------------------------------------------------------|
| `search-name`, `search-details`, `search-group`, `search-file`, `what-provides`, `resolve` | `filters`, `values` (array of string)                                  |
| `get-packages`, `get-updates`, `get-repo-list`                                             | `filters`                                                              |
| `get-dependencies`, `get-dependents`                                                                | `filters`, `package_ids`, `recursive` (boolean)                        |
| `get-details`, `get-files`, `get-update-detail`                                            | `package_ids`                                                          |
| `get-details-local`, `get-files-local`                                                     | `files` (array of absolute paths, see below)                           |
| `get-system-upgrades`                                                                      | none                                                                   |
| `download-packages`                                                                        | `package_ids`, `directory`                                             |
| `install-packages`, `update-packages`                                                      | `flags`, `package_ids`                                                 |
| `install-files`                                                                            | `flags`, `files`                                                       |
| `remove-packages`                                                                          | `flags`, `package_ids`                                                 |
| `trust-signing-key`                                                                        | `key_id`, `repo_id` (may be `null`)                                    |
| `refresh-cache`                                                                            | `force` (boolean)                                                      |
| `repo-enable`                                                                              | `repo_id`, `enabled` (boolean)                                         |
| `repo-set-data`                                                                            | `repo_id`, `parameter`, `value`                                        |
| `repo-remove`                                                                              | `flags`, `repo_id`, `autoremove` (boolean)                             |
| `repo-install`                                                                             | `flags`, `repo_id`, `repo` (object), `options` (object), see below     |
| `upgrade-system`                                                                               | `flags`, `upgrade_id`                                                  |
| `repair-system`                                                                            | `flags`                                                                |

`files` names private copies the daemon made of the files the client sent
over D-Bus as file descriptors, in a directory only root can read. They are
removed when the transaction is destroyed, so a helper must not rely on them
staying around after the job.

`repo-install` asks the helper to add a repository that the daemon read from
a repository file, and to refresh it:

```json
{"op":"run","job":"7","role":"repo-install","flags":[],
 "repo_id":"org.example.product",
 "repo":{"name":"Example Product","vendor":"Example Corp",
         "url":"https://packages.example.org/apt",
         "keys":[{"kind":"openpgp","data":"-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n..."}]},
 "options":{"suites":["stable"],"components":["main"]},
 "ctx":{...}}
```

| `repo` field | Type            | Meaning                                                                              |
|--------------|-----------------|--------------------------------------------------------------------------------------|
| `name`       | string          | Name of the repository, for display.                                                 |
| `vendor`     | string          | Name of its vendor, for display.                                                     |
| `url`        | string          | Location of the repository, always an `https` URL.                                   |
| `keys`       | array of object | The signing keys, at least one, each with its `kind` (the `type` in the file, such as `openpgp`) and its `data`. |

`repo_id` is a reverse-DNS name which is safe to use as a file name.
`options` holds the settings that are specific to the package manager. Its
values are strings, booleans, non-negative integers or arrays of strings, and
no string in it contains whitespace, a comma, a quote or a control character.
A helper ignores the options it does not know.

The daemon only sends `repo-install` to a backend whose name has an entry in
the table of backends in `lib/pk-repo-file-private.c`. For any other backend
it ends the transaction itself with `repo-not-supported-on-os`.

The helper must not replace an existing repository: if one with the same ID
or location is configured, it answers with `error` `repo-already-exists`. It
validates the keys with the tools of the package manager, and always enables
signature checks. If the metadata of the new repository was fetched and then
rejected, the helper removes what it wrote before it reports the error. If
the refresh failed for a reason that may go away, such as a network problem,
the repository stays, and the helper reports `repo-install-refresh-failed`.

A role the helper did not list in `hello` is answered with `error`
`not-supported`; the daemon does not send such requests normally.

### 4.3 `cancel`

```json
{"op":"cancel","job":"42"}
```

Sent when a client cancels the transaction. The helper should stop at the
next safe point, undo or complete what cannot be left half-done, and emit
`error` `transaction-cancelled` then `finished`.

### 4.4 `exit`

```json
{"op":"exit"}
```

Sent only while idle. The helper releases its resources and exits with 0.

## 5. Events

### 5.1 `hello`

```json
{"ev":"hello","protocol":1,"name":"my-backend","description":"A Spawned Backend",
 "author":"Jane Example <jane@example.org>",
 "roles":["search-name","resolve","install-packages","get-updates"],
 "filters":["installed","devel","free","newest"],"groups":["games","system"],
 "mime_types":["application/x-tar"],
 "transaction_flags":["simulate","allow-untrusted","only-download"],"parallel":false}
```

| Field                           | Type             | Meaning                                                   |
|---------------------------------|------------------|-----------------------------------------------------------|
| `protocol`                      | integer          | Must equal the daemon's version.                          |
| `name`, `description`, `author` | string, optional | Shown by clients; override the manifest.                  |
| `roles`                         | array of string  | Roles implemented. `cancel` is implied.                   |
| `filters`, `groups`             | array of string  | Filters honoured (negated forms implied) and groups used. |
| `mime_types`                    | array of string  | Accepted by `install-files`.                              |
| `transaction_flags`             | array of string  | `enum_transaction_flag` values the helper handles.        |
| `parallel`                      | boolean          | Reserved, must be `false`.                                |

The daemon refuses a transaction that carries a flag which is not in `transaction_flags`, so
a helper never sees a flag it did not list. A helper that leaves the field out is assumed to
handle the common flags: `simulate`, `allow-untrusted`, `remove-dependents`, `autoremove`, `purge`,
`just-reinstall`, `allow-reinstall` and `allow-downgrade`.

### 5.2 Progress and state

All carry `job`. `value` percentages are integers 0–100.

| Event                     | Fields                                          | Daemon call                                                                     |
|---------------------------|-------------------------------------------------|---------------------------------------------------------------------------------|
| `status`                  | `status` (`enum_status`)                        | `pk_backend_job_set_status`                                                     |
| `percentage`              | `value` (integer or `null` for "unknown")       | `pk_backend_job_set_percentage`; a value lower than the previous one is ignored |
| `item-progress`           | `package_id`, `status` (`enum_status`), `value` | `pk_backend_job_set_item_progress`                                              |
| `speed`                   | `value` (bytes per second)                      | `pk_backend_job_set_speed`                                                      |
| `download-size-remaining` | `value` (bytes)                                 | `pk_backend_job_set_download_size_remaining`                                    |
| `allow-cancel`            | `value` (boolean)                               | `pk_backend_job_set_allow_cancel`                                               |
| `require-restart`         | `restart` (`enum_restart`), `package_id`        | `pk_backend_job_require_restart`                                                |
| `invalidate-offline`      | none                                            | `pk_backend_invalidate_offline`                                                 |

```json
{"ev":"status","job":"42","status":"download"}
{"ev":"percentage","job":"42","value":37}
{"ev":"item-progress","job":"42","package_id":"foo;1.0;x86_64;main;","status":"install","value":50}
```

### 5.3 Results

Results are **batched**: emit the items of a query in one event, or a few
for very large sets. One item per event defeats the purpose.

`packages`: query results, `pk_backend_job_packages`. `info` is `enum_info`,
`summary` and `severity` (`enum_severity`, for updates) are optional. An
update without `severity` gets a default derived from its `info`.
Items already emitted for the job are dropped.

```json
{"ev":"packages","job":"42","items":[
  {"package_id":"foo;1.0;x86_64;main;","info":"installed","summary":"A foo"},
  {"package_id":"bar;2.1;x86_64;main;","info":"update-security","summary":"A bar","severity":"critical"}]}
```

`package-status`: what is happening to one package during a transaction,
`pk_backend_job_package_status`. No summary; `info` is a progress value of
`enum_info` (`downloading`, `installing`, `removing`, ...).

```json
{"ev":"package-status","job":"42","package_id":"foo;1.0;x86_64;main;","info":"installing"}
```

`details`: `pk_backend_job_details` per item. `group` is `enum_group`;
`summary`, `license`, `description`, `url`, `size` (installed bytes) and
`download_size` are optional.

```json
{"ev":"details","job":"42","items":[
  {"package_id":"foo;1.0;x86_64;main;","summary":"A foo","license":"GPL-2.0-or-later",
   "group":"system","description":"Long text\nwith newlines.","url":"https://example.org",
   "size":123456,"download_size":45678}]}
```

`update-details`: `pk_backend_job_update_details`. `restart` is
`enum_restart`, `state` is `enum_update_state`; the arrays, `update_text`,
`changelog` and the ISO 8601 timestamp `time_issued` are optional.
Each item of `issues` has a `kind` and a `url`, plus an optional `id` and `title`.

```json
{"ev":"update-details","job":"42","items":[
  {"package_id":"foo;1.1;x86_64;main;","updates":["foo;1.0;x86_64;installed;"],"obsoletes":[],
   "issues":[{"kind":"advisory","url":"https://example.org/advisory/1"},
             {"kind":"cve","url":"https://www.cve.org/CVERecord?id=CVE-2026-0001","id":"CVE-2026-0001"}],
   "restart":"none","update_text":"Fixes a crash.","changelog":"* 1.1: fix crash",
   "state":"stable","time_issued":"2026-09-01T10:00:00Z"}]}
```

`files`: `pk_backend_job_files`. `files` maps each path to an `enum_file_kind`
(`file`, `dir`, `link`, or `any` when the metadata does not say).
For `download-packages`, `package_id` may be `null` and `files` lists the
downloaded paths.

```json
{"ev":"files","job":"42","package_id":"foo;1.0;x86_64;main;",
 "files":{"/usr/bin/foo":"file","/usr/share/doc/foo":"dir"}}
```

`repo-details`: `pk_backend_job_repo_detail` per item; `name` is the name of
the repository for display, and is optional.

```json
{"ev":"repo-details","job":"42","items":[{"repo_id":"main","name":"Main repository","enabled":true}]}
```

`system-upgrades`: `pk_backend_job_system_upgrade` per item. `id` is what a later
`upgrade-system` request carries as `upgrade_id`; `kind` is `enum_release_kind`
(`stable`, `development` or `snapshot`, the AppStream release types). The
other fields are optional: `os_id` is the AppStream component ID of the target
operating system (the daemon fills in the running OS when it is absent),
`version` the version of its AppStream release, `name` and `summary` are for
display, `download_size` is in bytes and `url` points to the release notes.

```json
{"ev":"system-upgrades","job":"42","items":[
  {"id":"example-27","kind":"stable","os_id":"org.example.os","version":"27",
   "name":"Example OS 27","summary":"The next stable release","download_size":1500000000,
   "url":"https://example.org/releases/27"}]}
```

### 5.4 Errors, interaction, logging

`error`: `code` is `enum_error`, `details` is optional free text. Only the
first error of a job counts. `finished` must still follow. The exit code is
derived as for compiled backends.

```json
{"ev":"error","job":"42","code":"package-not-found","details":"No package matches 'foo'"}
```

`eula-required`: at most once per job, then `finished`; the daemon sets the
exit code `eula-required`. Once accepted, the id appears in
`ctx.accepted_eulas` of the retried job. `vendor_name` and
`license_agreement` are optional.

```json
{"ev":"eula-required","job":"42","eula_id":"vendor-eula-1","package_id":"foo;1.0;x86_64;main;",
 "vendor_name":"Vendor","license_agreement":"Full text…"}
```

`signing-key-required`: at most once per job, then `finished`; exit code
`key-required`. Everything but `repo_id` and `key_id` is optional.

```json
{"ev":"signing-key-required","job":"42","package_id":"foo;1.0;x86_64;main;",
 "repo_id":"main","key_url":"https://example.org/key.gpg",
 "key_userid":"Example Signing Key <key@example.org>","key_id":"0123456789ABCDEF",
 "key_fingerprint":"…","key_timestamp":"2026-01-01T00:00:00Z"}
```

`log`: a message for the daemon log, never shown to clients. `level` is
`debug` or `info`; anything else is logged as a warning. `job` may be
`null` outside a job. Replaces the old `message` and `data` lines.

```json
{"ev":"log","job":"42","level":"info","message":"Refreshing 3 repositories"}
```

### 5.5 `finished`

```json
{"ev":"finished","job":"42"}
```

Ends the job; later events for the same id are ignored.

## 6. Example session

```
→ {"op":"hello","protocol":1,"daemon_version":"2.0.0"}
← {"ev":"hello","protocol":1,"name":"example","roles":["search-name","install-packages"],"filters":["installed"],"groups":[],"mime_types":[],"parallel":false}
→ {"op":"run","job":"1","role":"search-name","filters":["~installed"],"values":["foo"],"ctx":{"locale":"C","uid":1000,"background":false,"interactive":true,"cache_age":null,"proxy":{},"accepted_eulas":[]}}
← {"ev":"status","job":"1","status":"query"}
← {"ev":"packages","job":"1","items":[{"package_id":"foo;1.0;x86_64;main;","info":"available","summary":"A foo"}]}
← {"ev":"finished","job":"1"}
→ {"op":"run","job":"2","role":"install-packages","flags":[],"package_ids":["foo;1.0;x86_64;main;"],"ctx":{…}}
← {"ev":"status","job":"2","status":"download"}
← {"ev":"package-status","job":"2","package_id":"foo;1.0;x86_64;main;","info":"downloading"}
← {"ev":"percentage","job":"2","value":50}
→ {"op":"cancel","job":"2"}
← {"ev":"error","job":"2","code":"transaction-cancelled","details":"Cancelled by user"}
← {"ev":"finished","job":"2"}
   (5 s idle)
→ {"op":"exit"}
   (helper exits 0)
```

## 7. Writing a helper without the Python library

1. Read `PK_BACKEND_PROTOCOL_FD` and open it for reading and writing.
2. Read lines until EOF, parse each as JSON: answer `hello`, run `run`, set
   a cancel flag on `cancel`, leave the loop on `exit`.
3. Write one compact JSON object per line and flush after each.
4. Always end a job with `finished`, also after `error` and when the
   implementation throws. Never exit mid-job.
5. On `SIGTERM`, end the running job with `transaction-cancelled` and
   `finished` if that is quick, then exit.
