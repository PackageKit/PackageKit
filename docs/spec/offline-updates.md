Title: Offline Updates using PackageKit and systemd

Updating packages while the system is in use can break running applications
and services. An *offline update* is therefore downloaded while the system is
running, but only applied in a special boot mode in which nothing but the
update tool runs. PackageKit implements this as described in
[systemd.offline-updates(7)](https://www.freedesktop.org/software/systemd/man/systemd.offline-updates.html).

The same mechanism is used for *offline system upgrades*, which move the
system to a new release of the operating system.

Frontends get everything they need from the
`org.freedesktop.packagekit1.Offline` D-Bus interface, or from the
`PkOfflineUpdate` object of the GLib library.

## The life of an offline update

An offline update goes through three steps:

1. It is **prepared**: an `UpdatePackages` or `UpgradeSystem` transaction that
   runs with the `only-download` flag downloads everything that is needed,
   and PackageKit remembers what the transaction was about. Preparing needs
   no authorization.
2. It is **scheduled**: a client calls `Schedule` to tell PackageKit that the
   prepared update or system upgrade should be applied. This needs
   authorization.
3. It is **applied**: the system enters update mode, and the
   `pk-offline-update` tool runs the prepared transaction. Afterwards the
   results can be read from the `Results` property.

What is prepared and what is scheduled can be read from the `PreparedUpdate`,
`PreparedUpgrade` and `Scheduled` properties. All of them are dictionaries
that are empty if there is nothing, and all of them send change notifications.

## How a scheduled update gets applied

There are two schemes, and which one is used depends on the version of systemd.

### Registered updates

With systemd 264 or later, PackageKit only *registers* what is scheduled with
systemd, and the user decides when it is applied: whoever shuts down or reboots
the system can ask logind to apply registered updates first. Desktop
environments do this by passing the `SD_LOGIND_APPLY_OFFLINE_UPDATE` flag to
`PowerOffWithFlags()`, `RebootWithFlags()` and related calls, and on the
command line there is `systemctl reboot --apply-offline-update`.

The update is then applied in update mode, and systemd executes the operation
that was asked for afterwards. So if the user chose to power off, the machine
is off once the update has been installed, and does not reboot. For package
updates, systemd only restarts userspace to get into update mode by default,
for system upgrades it reboots the machine. This can be changed with the
`OfflineUpdateApplyMode` and `OfflineUpgradeApplyMode` keys in
`PackageKit.conf`.

Nothing is applied if nobody asks for it. The `OfflineUpdatePending` property
of logind tells whether an update is registered (which may also be of
another update tool).

systemd forgets all registrations when the system is rebooted, and PackageKit
does not register an update again on its own. If the system was rebooted
without applying the update, it is still prepared, but not scheduled anymore.

### The legacy trigger

Older versions of systemd follow the legacy trigger scheme: To have the update
applied there, `Schedule` has to be called with the `legacy-trigger` option.
PackageKit then creates the `/etc/system-update` symlink, which makes the
*next boot* go into update mode, no matter how the system was shut down.
Once the update has been installed, the system is rebooted again, or powered
off if the `action` option said so.

This replaces the trigger of any other update tool, as only one tool can use
the symlink at a time.

If systemd can apply registered updates, the `legacy-trigger` option is
ignored. Frontends that want to support both should therefore always set it.

## What to do if you're a frontend

- Download the updates with the `only-download` transaction flag. If this was
  successful, `PreparedUpdate` contains the package IDs.
- Offer the user to install the updates on the next shutdown or reboot. Once
  they agree, call `Schedule` with the `legacy-trigger` option set.
- Look at the `legacy-trigger` key of the `Scheduled` property afterwards:
    - If it is true, the next boot applies the update. Restart the computer
      the usual way.
    - If it is false, look at `OfflineUpdatePending` of logind, and pass the
      `SD_LOGIND_APPLY_OFFLINE_UPDATE` flag when the user shuts down or
      reboots and wants the updates to be installed.
- After each boot, read the `Results` property. If it is not empty, tell the
  user how the update went, and call `ClearResults` once that has happened.
  Results that nobody clears expire a day after the system came up again.
- After each boot, also check whether there still is an update that is
  prepared but not scheduled, and offer it again if that makes sense.

A scheduled update is only attempted once. If it fails, it is not scheduled
anymore. If it failed before any package was changed, it is still prepared
and can be scheduled again.

To withdraw what is scheduled, call `Cancel`. The prepared update is kept.

### When prepared updates go away

What was prepared only fits the system it was prepared for. PackageKit
therefore drops a prepared update and a prepared system upgrade, and
unschedules them if needed, as soon as

- packages were installed, updated or removed, by PackageKit or by another
  tool that tells PackageKit about it,
- repositories were enabled, disabled, changed or removed.

The backend may also drop either of the two if it finds that it can not be
used anymore, for example because refreshing the package cache has brought
newer updates. A prepared update is dropped as well if `GetUpdates` finds
that there are no updates anymore.

Preparing something else has a similar effect: if an update is scheduled and
another one with other packages gets prepared, the new one takes its place and
is *not* scheduled, as nobody has agreed to install it. The same is true for
system upgrades. Preparing the same content again changes nothing.

Frontends learn about all of this from the change notifications of the
properties.

## What to do if you're a backend

- If the transaction flags contain `only-download`, download all the metadata
  and packages for the transaction, but don't apply it. A later run of the
  same transaction without the flag must then work without network access.
- If refreshing the package cache has changed the package data, call
  `pk_backend_invalidate_offline()` to drop any offline update/upgrade.
  PackageKit does not drop them after each refresh on its own, as it can not know
  whether anything relevant has changed.
- If your package manager can run hooks after it has changed packages, let it
  call the `StateHasChanged` D-Bus method with the reason `posttrans`. This
  way, updates that are prepared also get dropped if the user installs
  something with the native tools.

## Testing offline updates

These steps work with any backend. The dummy backend has a few updates that
never go away, which makes it a good choice for a test machine.

- Download all updates and schedule them:
  `pkgcli offline-update prepare`
- Observe that you are only asked to authenticate for scheduling the update,
  not for the download.
- Check what is prepared and whether it is scheduled:
  `pkgcli offline-update status`
- With systemd 264 or later, confirm that the update is registered:
  `busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager OfflineUpdatePending`
  should not print `no`. Then run `systemctl reboot --apply-offline-update`.
- With an older systemd, confirm that the `/etc/system-update` symlink exists,
  and reboot.
- Observe that the updates are applied by `packagekit-offline-update.service`,
  or by `packagekit-offline-update-legacy.service` on an older systemd, with
  plymouth going from 0% to 100%.
- Confirm that the system comes back with the updates applied, and that
  `pkgcli offline-update status` reports the last offline update as
  successful.
- Schedule an update again, and reboot without applying it. With systemd 264
  or later, the status should then say that the update is not triggered
  anymore, while the packages are still prepared. `pkgcli offline-update trigger`
  schedules them again.
- `pkgcli offline-update cancel` withdraws a scheduled update.

On a systemd that can not apply registered updates, the update tool can also
be tried without rebooting: schedule the update, and then run
`sudo PK_OFFLINE_UPDATE_TEST=1 /usr/libexec/pk-offline-update`.
