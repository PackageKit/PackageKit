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

An offline update goes through two steps:

1. It is **scheduled**: an `UpdatePackages` or `UpgradeSystem` transaction that
   runs with the `schedule-offline` flag downloads everything that is needed,
   but does not change the system. If the download was successful, PackageKit
   records the package IDs or the upgrade ID together with the transaction
   flags, and registers the offline update with systemd. The transaction needs
   the authorization to schedule an offline update or an offline system
   upgrade, and not the one to update packages on the running system. If the
   `allow-untrusted` flag is set as well, the authorization to install
   untrusted packages is needed in addition.
2. It is **applied**: the system enters update mode, and the
   `pk-offline-update` tool runs the same transaction again, without the
   `schedule-offline` flag and from the package cache. Afterwards the results
   can be read from the `Results` property.

The scheduled offline update can be read from the `Scheduled` property. Both
properties are dictionaries that are empty if there is nothing, and both send
change notifications.

Only one offline update can be scheduled at a time. Scheduling an update
replaces a scheduled system upgrade, and the other way around.


## How a scheduled update gets applied

There are two ways, and which ones are available depends on the version of
systemd.

### Registered updates

With systemd 264 or later, the user decides when the scheduled offline update
is applied: whoever shuts down or reboots the system can ask logind to apply
registered updates first. Desktop environments do this by passing the
`SD_LOGIND_APPLY_OFFLINE_UPDATE` flag to `PowerOffWithFlags()`,
`RebootWithFlags()` and related calls, and on the command line there is
`systemctl reboot --apply-offline-update`.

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
does not register an offline update again on its own. If the system was
rebooted without applying the offline update, the PackageKit daemon drops it
when it starts, and `Scheduled` is empty. The downloaded packages stay in the
cache of the package manager, so scheduling the same update again is quick.

### The trigger

The `Trigger` method makes the *next boot* go into update mode, no matter how
the system was shut down. Once the offline update has been installed, the
system is rebooted again, or powered off, depending on the action that was
passed to `Trigger`. The `triggered` and `action` keys of the `Scheduled`
property tell whether the offline update is triggered.

With a systemd older than version 264, the trigger is the only way to get an
offline update applied. PackageKit then creates the `/etc/system-update`
symlink, and replaces the trigger of any other update tool, as only one tool
can use the symlink at a time.

With systemd 264 or later, `Trigger` is for clients that can not pass the
flag to logind, like a cron job on a machine nobody sits at. PackageKit then
writes `/etc/system-update` as a file that names its registered update, and
`Trigger` fails if another update tool has set up a trigger already.

A triggered offline update is not dropped by a reboot. Scheduling something
else removes the trigger, scheduling the same packages with the same flags
again keeps it.

## What to do if you're a frontend

- Offer the user to install the updates on the next shutdown or reboot. Once
  they agree, run `UpdatePackages` with the `schedule-offline` transaction
  flag. Simulate the transaction first if you want to show what it does, a
  simulation schedules nothing. A frontend that wants the download to be done
  before the user is asked can run the same transaction with `only-download`
  in the background before.
- If the transaction was successful, `Scheduled` contains the package IDs.
  Look at `OfflineUpdatePending` of logind then:
    - If an update is registered there, pass the
      `SD_LOGIND_APPLY_OFFLINE_UPDATE` flag when the user shuts down or
      reboots and wants the updates to be installed.
    - If the property does not exist or is `no`, systemd can not apply
      registered updates. Call `Trigger`, and restart the computer the usual
      way.
- After each boot, read the `Results` property. If it is not empty, tell the
  user how the update went, and call `ClearResults` once that has happened.
  Results that nobody clears expire a day after the system came up again.
- If `Scheduled` is empty after a boot and there are still updates, offer them
  again if that makes sense.

A scheduled offline update is only attempted once. Whether it succeeds or
fails, nothing is scheduled afterwards.

To withdraw the scheduled offline update, call `Cancel`. This removes the
registration and the trigger as well.

If a backend does not support the `schedule-offline` flag, the transaction
fails with `NotSupported` before anything is downloaded.

### When a scheduled update goes away

The downloaded packages only fit the system they were selected for.
PackageKit therefore drops the scheduled offline update, together with its
trigger, as soon as

- packages were installed, updated or removed, by PackageKit or by another
  tool that tells PackageKit about it,
- repositories were enabled, disabled, changed or removed.

The backend also drops it if the downloaded packages can not be used anymore,
for example because refreshing the package cache has brought newer updates. A
scheduled update, but not a scheduled system upgrade, is dropped as well if
`GetUpdates` finds that there are no updates anymore.

Frontends learn about all of this from the change notifications of the
`Scheduled` property.

## What to do if you're a backend

- List `schedule-offline` in the transaction flags your backend supports.
  PackageKit does not pass the flag to a backend that does not declare it.
- If the transaction flags of `UpdatePackages` or `UpgradeSystem` contain
  `schedule-offline`, download all the metadata and packages for the
  transaction, but don't apply it, exactly as for `only-download`. A later run
  of the same transaction without the flag must then work without network
  access. The only other flags that can come with `schedule-offline` are
  `allow-untrusted`, `autoremove` and `simulate`, and the first two are passed
  again when the update is applied.
- Do not record anything yourself. PackageKit schedules the offline update
  once the job has finished successfully.
- If refreshing the package cache has changed the package data, call
  `pk_backend_invalidate_offline()` to drop the scheduled offline update. A
  spawned backend sends the `invalidate-offline` event instead.
  PackageKit does not drop it after each refresh on its own, as it can not know
  whether anything relevant has changed.
- If your package manager can run hooks after it has changed packages, let it
  call the `StateHasChanged` D-Bus method with the reason `posttrans`. This
  way, a scheduled offline update also gets dropped if the user installs
  something with the native tools.

## Testing offline updates

These steps work with any backend that supports the `schedule-offline` flag.
The dummy backend has a few updates that never go away, which makes it a good
choice for a test machine.

- Download all updates and schedule them:
  `pkgcli offline-update prepare`
- Observe that you are asked to authenticate for scheduling an offline
  update, and that an unprivileged user without that authorization can still
  run `pkgcli update --download-only`.
- Check what is scheduled and whether it is triggered:
  `pkgcli offline-update status`
- With systemd 264 or later, confirm that the update is registered:
  `busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager OfflineUpdatePending`
  should not print `no`. Then run `systemctl reboot --apply-offline-update`.
- With an older systemd, `pkgcli offline-update prepare` has triggered the
  update as well. Confirm that the `/etc/system-update` symlink exists, and
  reboot.
- Observe that the updates are applied by `packagekit-offline-update.service`,
  or by `packagekit-offline-update-legacy.service` on an older systemd, with
  plymouth going from 0% to 100%.
- Confirm that the system comes back with the updates applied, and that
  `pkgcli offline-update status` reports the last offline update as
  successful.
- With systemd 264 or later, schedule an update again and reboot without
  applying it. The status should then say that no offline update is scheduled.
- Schedule an update once more, run `pkgcli offline-update trigger`, and
  reboot the usual way. The update is applied on any version of systemd.
- `pkgcli offline-update cancel` withdraws a scheduled update and its trigger.
- `pkgcli upgrade-os --offline ID` schedules a system upgrade the same way.

On a systemd that can not apply registered updates, the update tool can also
be tried without rebooting: schedule and trigger the update, and then run
`sudo PK_OFFLINE_UPDATE_TEST=1 /usr/libexec/pk-offline-update`.
