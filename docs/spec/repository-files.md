Title: Repository Files

A *repository file* describes a third-party package repository in a way that
does not depend on the distribution. A software vendor publishes one file with
the extension `.pkgrepo`, and a user who opens it in a software center gets the
repository registered with the package manager of the system, including its
signing keys. If the vendor does not support the distribution in use, the user
is told so and is pointed to a help page of the vendor.

The file is given to PackageKit with the `RepoInstall` method of a transaction.
PackageKit selects the section of the file that fits the running system and
hands it to the backend, which registers the repository and refreshes its
caches.

A repository file comes from the internet and is read by a system service, so
the format is deliberately small and strict.

## Example

```toml
[pkgrepo]
format = 1

[info]
id = "org.example.product"
name = "Example Product"
vendor = "Example Corp"
homepage = "https://www.example.org/"
help-url = "https://www.example.org/help/linux"
suggested-packages = ["example-product"]

[repo."apt.*"]
keys = ["main"]
url = "https://packages.example.org/apt"
suites = ["${VERSION_CODENAME}"]
components = ["main"]

[repo."apt.ubuntu.*"]
keys = ["main"]
url = "https://packages.example.org/ubuntu"
suites = ["${VERSION_CODENAME}"]
components = ["main"]

[repo."dnf.fedora.*"]
keys = ["main"]
url = "https://packages.example.org/rpm/fedora/$releasever/$basearch"

[key.main]
type = "openpgp"
data = '''
-----BEGIN PGP PUBLIC KEY BLOCK-----

mDMEayh4/hYJKwYBBAHaRw8BAQdAorL4wJbbgzSnU7XG4gWlpKmr2wW1itS+ba9T
...
-----END PGP PUBLIC KEY BLOCK-----
'''
```

## Syntax

The syntax is a subset of [TOML](https://toml.io/). Every valid repository file
is a valid TOML document with the same content, so it can be written and
checked with ordinary TOML tools. Most of TOML is not permitted, however, and
PackageKit rejects a file that uses anything which is not described here.

A file is UTF-8 text with Unix line endings, and has no byte order mark.
The space is the only whitespace within a line; tabs are not permitted.
The last line may lack its newline (although adding one is recommended).

Each line is either empty, a comment, a table header or a key with its value.
Leading and trailing spaces are ignored, and a comment may follow a table header
or a value. A comment starts with `#` and consists of printable ASCII characters.

### Tables

There are four kinds of table, and their headers are written without any
spaces between the brackets:

| Header              | Content                                          |
|---------------------|--------------------------------------------------|
| `[pkgrepo]`         | The format version                               |
| `[info]`            | The description of the repository and its vendor |
| `[key.NAME]`        | A signing key                                    |
| `[repo."SELECTOR"]` | The repository for one kind of system            |

The file starts with the line `[pkgrepo]`, without any space or comment on that
line. This makes the first ten bytes of every repository file the same, by
which the file type is recognized. The media type of repository files is
`application/vnd.packagekit.repo`. The `[info]` table follows as the second
table, and all other tables can be in any order. No table can occur twice.

A file has at most 64 tables, and a table at most 64 keys.

The `NAME` of a key table starts with a lower-case letter, which is followed by
lower-case letters, digits and hyphens, and it is at most 32 characters long.
The `SELECTOR` is always written in double quotes, and is explained below.

### Keys and values

A key has the same form as the name of a key table, with up to 64 characters.
It is followed by `=` and the value, with any number of spaces around the `=`.
A key can only be set once per table. There are five types of value:

String
:   Text in double quotes on one line, at most 1024 bytes long. A double quote
    is written as `\"` and a backslash as `\\`; there are no other escape
    sequences. Strings consist of printable ASCII characters, except for
    `name` and `vendor` in `[info]`, which can contain any printable Unicode
    character.

Multi-line string
:   Text between two lines of three apostrophes: the opening `'''` ends the
    line of the key, and the string ends with a line that consists of `'''`,
    which only a comment may follow.
    The text between them is taken exactly as it is, including its last
    newline, and is at most 64 KiB of printable ASCII. It must not contain
    any apostrophe. This type is only permitted for `data` in a key table.

Boolean
:   `true` or `false`.

Integer
:   A decimal number without sign and without leading zeros, of at most nine
    digits.

List
:   Strings in square brackets, separated by commas, as in `["a", "b"]`. A
    list is written on one line, has no comma after the last item, and holds
    at most 32 items. It can be empty.

## Format version

```toml
[pkgrepo]
format = 1
```

`format` is the major version of the format, and the only key of this table.
The current version is 1.

The version only changes if a file of the new version can not be understood by
existing software. PackageKit rejects a file with a higher version than it
knows, but still reads its `[info]` table, so that the user gets to see the
help page. The syntax described above, the `[pkgrepo]` table and the keys of
`[info]` that are mandatory today stay the same in all versions.

New keys can be added to the format without a new version. For that reason a
key that is not known is not an error: it is ignored in `[pkgrepo]`, `[info]`
and key tables, and passed on to the backend in a repository section.

## Describing the repository

The keys of the `[info]` table are:

`id` (string)
:   The ID under which the repository is registered. It is a reverse-DNS name
    in lower case, like `org.example.product`, with two to eight segments and
    at most 64 characters. A segment starts with a letter or a digit, and may
    also contain `-` and `_`. The ID becomes the unique name of the repository
    on the system.

`name` (string)
:   The name of the repository, to be shown to the user.

`vendor` (string)
:   The name of the organization that provides the repository.

`homepage` (string)
:   The website of the vendor.

`help-url` (string)
:   A page that explains which distributions are supported, and how to get
    the software on other systems. The user is sent there if the repository
    can not be added.

`suggested-packages` (list, optional)
:   The names of up to 16 packages which the user most likely wants to
    install from the repository. A software center may offer to install
    them. PackageKit never installs any package mentioned in the repository
    file autonomously.

All keys except for `suggested-packages` are mandatory.

`name` and `vendor` are at most 64 characters long. They have no space at the
start or the end and no two spaces in a row, and can not contain `<`, `>`, `&`
or `$`. Invisible characters and characters that change the direction of text
are not permitted either, and a combining mark must follow the character it
belongs to.

The two URLs start with `https://` and a host name, see the rules for the
repository URL below. They can have a query and a fragment.

Everything in the `[info]` table is a claim of whoever wrote the file. Software
that displays these values should make clear that they are not verified, and
show the host name of the repository URL along with them.

## Signing keys

```toml
[key.main]
type = "openpgp"
data = '''
-----BEGIN PGP PUBLIC KEY BLOCK-----
...
-----END PGP PUBLIC KEY BLOCK-----
'''
```

A key table holds one key that repository sections refer to by the name of
the table. Its keys are:

`type` (string)
:   The kind of key. The only type defined so far is `openpgp`.

`data` (multi-line string)
:   The public key. For the `openpgp` type it is one ASCII-armored public key
    block that holds a single certificate: the `BEGIN` line, optional armor
    headers of the form `Name: text`, an empty line, the lines with the
    encoded key of up to 76 characters each, and the `END` line.

## Repository sections

A repository section defines how the repository is set up for one backend, and
optionally for one distribution and release. Its keys are:

`keys` (list)
:   The names of one to four key tables. Packages from the repository must be
    signed by one of these keys.

`url` (string)
:   The location of the repository.

`derivatives` (boolean, optional)
:   Whether the section also applies to distributions which are derived from
    the one it names. See below for the details.

All other keys are specific to the backend:

| Backend       | Key               | Type    | Meaning                                                                                                                             |
|---------------|-------------------|---------|-------------------------------------------------------------------------------------------------------------------------------------|
| `apt`         | `suites`          | list    | The suites to use, like `stable`. Mandatory.                                                                                        |
| `apt`         | `components`      | list    | The components to use, like `main`. Mandatory.                                                                                      |
| `apt`         | `architectures`   | list    | The Debian architectures the repository has packages for, like `amd64`. If it is missing, all architectures of the system are used. |
| `dnf`, `zypp` | `signed-metadata` | boolean | Whether the metadata of the repository is signed as well, and must be verified.                                                     |

Suites of the form `stable/` for repositories without components are not
supported.

The values of backend-specific keys are strings, lists of one to eight
strings, booleans or integers. A string is non-empty and consists of letters,
digits and the characters `.`, `_`, `+`, `/`, `:`, `~` and `-`.

A file may contain sections for backends that PackageKit does not know. They
are never selected, and nothing but their syntax is checked.

### Repository URL

A repository URL has the form `https://HOST/PATH`. The host is a DNS name in
lower case with at least two labels, of which the last one starts with a
letter; IP addresses, ports and user names are not permitted. The path consists of segments of letters, digits and
the characters `.`, `_`, `~`, `+` and `-`. It has no query, no fragment and no percent-encoded
characters, and no segment is `.` or `..`.

### Variables

Strings in a repository section can refer to values from the
[os-release](https://www.freedesktop.org/software/systemd/man/os-release.html)
file of the system with `${NAME}`. The following variables are available:

`ID`, `VERSION_ID`, `VERSION_CODENAME`, `UBUNTU_CODENAME`, `DEBIAN_CODENAME`

In a URL, variables can only be used in the path. A variable counts as not set
if the system does not define it or its value is empty. The same is true if
the value contains anything but letters, digits, `.`, `_` and `-`, if it
starts or ends with a dot, or has two dots in a row. A section that refers to a variable which is
not set does not apply to the system.

In the URL of `dnf` and `zypp` sections, `$releasever` and `$basearch` can be
used in addition. These are not replaced by PackageKit but by the package
manager, as in any other repository definition for these tools. They can not
be followed directly by a letter, a digit, an underscore or a `${NAME}`
variable.

Any other use of `$` is an error.

### Selectors

The selector in the header of a repository section names the systems the
section is for. It has one of three forms:

| Selector                 | Applies to                       |
|--------------------------|----------------------------------|
| `BACKEND.*`              | Any system that uses the backend |
| `BACKEND.DISTRO.*`       | Any release of a distribution    |
| `BACKEND.DISTRO.RELEASE` | One release of a distribution    |

`BACKEND` is the name of a PackageKit backend, for example `apt`, `dnf` or `zypp`.

`DISTRO` is the `ID` from *os-release*, like `debian` or `fedora`.

`RELEASE` is either the `VERSION_CODENAME` or the `VERSION_ID` from
os-release, like `trixie` or `13`. Since it may contain dots, it is everything
that follows the second dot of the selector.

### Section selection at install-time

PackageKit tries the sections for the backend in use in this order, and takes
the first one that exists and applies:

1. the release by its code name, e.g. `apt.ubuntu.resolute`
2. the release by its version, e.g. `apt.ubuntu.26.04`
3. the release by its version with components removed from the end, one at a
   time: on a system with the version `9.4`, the selector `dnf.rhel.9`
4. any release of the distribution, e.g. `apt.ubuntu.*`
5. for each distribution in `ID_LIKE`, in the order given there: any release
   of that distribution, if the section sets `derivatives = true`
6. any distribution, e.g. `apt.*`

Steps for which *os-release* lacks the necessary value are skipped.

A section that names a release is never used for a derived distribution: a
release of a derivative is not the release of its parent that happens to have
the same number. If a section is meant for derivatives, it has to be the one
for any release, and can make use of variables like `UBUNTU_CODENAME` which
derivatives set.

If no section applies, the repository can not be added, and the user is
referred to the `help-url`.

## Registration with the system

The backend registers the repository under the ID from the `[info]` table, so
that the repository can be disabled, enabled and removed like any other. A
repository can not be added if one with the same ID or the same location is
already configured; to change a repository, it has to be removed first.

How the settings map to the package manager:

| Backend       | Result                                                                                                      |
|---------------|-------------------------------------------------------------------------------------------------------------|
| `apt`         | A deb822 source file with the key embedded as `Signed-By`, so the key is only valid for this repository.    |
| `dnf`, `zypp` | A repository definition with package signature checks enabled. The keys are imported into the RPM key ring. |

On RPM-based systems an imported key is trusted for packages from any
repository, and it stays in the key ring when the repository is removed.

## Notes for vendors

* A single section for a backend, like `apt.*`, with variables in the URL or
  the suite, is enough in many cases. More specific sections are only needed
  where a distribution or release differs.
* `pkgcli repo-check FILE` validates a file and prints the sections it has.
* A package from the repository should not register the repository a second
  time under another name, since the package manager would then see the same
  location twice.
* The file holds a copy of the key as it was when the file was written. If
  the key of the repository changes, or a new signing subkey is added to it,
  users have to remove the repository and add it again with a new file. A key
  that is valid for a long time avoids this.
