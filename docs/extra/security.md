Title: Security and PackageKit

This document is a brief overview of security policies and notes about security
in the PackageKit project. It has been written by the PackageKit authors, and
should not be treated as independent analysis. This document has been written as
packagekitd is a system activated daemon running as the root user (uid 0), which
means the package management system is run as root also. The daemon receives
untrusted input from the client, which means the daemon is security sensitive.

First, a high level overview, in this case using the hif backend as an example:

```
gpk-update-icon      gpk-application
      |                 ___/
   [D-Bus]  __[D-Bus]__/
      |    /
 packagekitd -- [D-Bus] -- polkitd-1
      |
    thread using libhif (using librepo, hawkey, etc)
```

packagekitd does not expose itself remotely over XMLRPC or other remote
interface, and so a remote denial of service or exploit is impossible without a
serious exploit of other services such as D-Bus. It advertises a simple interface
that can be queried by clients in unprivileged and privileged modes.
The privileged modes are controlled using PolicyKit, and policy and the
authentication mechanism is deferred to the polkitd-1 service.

When a privileged method is executed, the daemon checks with polkitd-1 daemon
for whether the client is authorized for the action it wants to perform.
This may involve the user authenticating that they are either the user (by
typing their password) or that they are an administrative user (by typing the
root password or the password of a user designated as an administrative user).
The authorization check can take some time, but the daemon can process other
requests whilst waiting for user input. Please see the the PolicyKit-1 man page
for more information.

The packagekitd daemon is started using D-Bus system activation, which means it
is started without any environment (no PATH, etc) and therefore is impossible to
exploit by preloading other libraries. It is also running as uid 0, and so
requires root privileges to inject code into it.

A typical transaction would be for the client to request a TID (transaction ID)
to which the server responds by creating a transaction instance and exposing
this on the system bus. The client then connects to this interface, and executes
the chosen method. This method will emit signals such as `::Package()`, then
`::Finished()` and then after a number of seconds `::Destroy()` which will remove
the interface from the bus.

There is a concern that a session service can be written to automatically
authenticate methods, and replace the native client, but this is not possible.

When authenticating, polkitd-1 passes a cookie to the authentication agent. If
the user enters the right password, the authentication agent calls
AuthenticationAgentResponse on the Authority with the cookie for the
authentication request. If the caller of AuthenticationAgentResponse is not
uid 0, then it is ignored.

The authentication setuid root polkit-agent-helper-1 only decides to invoke this
method if the user actually successfully authenticated. This of course relies on
polkit-agent-helper-1 being a secure program. This is easy to verify since
this is just over 300 lines of code and only depends on PAM (which is supposed
to be secure) up until we have decided that the user successfully authenticated.
Only when that is done, we initialize other libraries to send the message.

## Possible attack vectors

- A client could cause a local DoS (denial of service) by repeatedly calling
  CreateTransaction without then calling a method to use this TID. This is mitigated by
  timing out Tid request after a present number of seconds, and the effect can be
  limited with a config variable (SimultaneousTransactionsForUid).

- A client could keep the system from ever being updated by calling
  DaemonYield over and over, as it stops the waiting and background
  transactions of every user and refuses new ones until the daemon has quit.
  This is mitigated by requiring admin authentication for it
  (org.freedesktop.packagekit.daemon-yield); native package managers that use
  it run as root and do not need to ask.

- Local DoS by repeatedly calling non-privileged methods such as Resolve and
  SearchName. This could be mitigated by limiting the number of requests per
  second for a certain seat, although no code has been written to do this at
  present.

- A privileged method could be requested and then ignored or hidden by the
  window manager. This is mitigated by not blocking the daemon when processing
  authentication, and timing-out the authentication after a number of seconds if
  authentication credentials are not supplied.

- Passing untrusted input to the backend which could be used to crash and
  exploit the underlying package system. This is mitigated by rejecting invalid
  input to methods, and testing filenames for existence before they are passed
  to the backend.

- Issuing a large amount of data to a method to cause a local denial of
  service, for instance calling Resolve with millions of parameters. This is
  mitigated in the daemon by checking for a sane number of requests
  (MaximumPackagesToProcess) for each method, and also limiting the total length
  of the data.

- Any local user can hand the daemon a repository file with RepoInstall, and
  the daemon reads it before it asks for authorization, since what the user
  has to authorize depends on the file. The reader for these files is kept
  small for that reason: it accepts a strict subset of TOML, makes a single
  pass without recursion, and bounds the size of everything. It is tested
  against a corpus of malformed files and against a standard TOML parser.

- A repository file is written by whoever offers it for download, and its
  description of the repository and its vendor is not verified by anyone. The
  one fact about the origin of a repository is the host name it is fetched
  from, which is why the authentication dialog names the host first and words
  the vendor as a claim. Frontends should do the same.

- Adding a repository hands the system to its vendor: the repository can ship
  a newer version of any package, which is installed with the next update.
  RepoInstall therefore always needs admin authentication
  (org.freedesktop.packagekit.system-sources-install), which is not kept, and
  a repository file can not turn off signature checks, use anything but https,
  replace an existing repository or have packages installed.

- On RPM-based systems the signing key of an added repository is imported
  into the RPM key ring, where it is trusted for packages of any repository
  and stays when the repository is removed. On APT-based systems the key is
  bound to the one repository.

- A repository is kept if its first refresh failed for a reason that may go
  away, like a network problem, and is removed again if its metadata was
  fetched and did not match the signing keys.

- The HTTP and FTP proxies that are sent by the session may contain embedded
  usernames and passwords. Whilst these are sent in plain text over the system
  D-Bus (FIXME?), the file they are stored in is only readable by root.

- The matching of sessions to proxies assumes that the user cannot spoof a
  logind session. A login session belongs to exactly one user, so proxy
  settings cannot leak between users; a process run using sudo inside a session
  does use the proxy that session registered.
  This is manifested when a graphical application is run using sudo (which you
  should never do, but I digress) and different proxy settings may be used from
  the user settings. It also allows applications run using sudo to use the proxy
  specified by root, which may be different.

- The proxy state is stored in `/run/packagekit`, which is created by and
  only accessible to root, so users can neither read other sessions' proxy
  credentials nor tamper with the stored settings.

