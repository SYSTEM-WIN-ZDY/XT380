# Process permissions and consent

Include `xapi.h` or `xtuiapi.h`. The public spelling `UserPermisson` is intentional.
The structure contains seven boolean fields, in this exact order:

| Field | Code | Failure bit |
| --- | --- | --- |
| `ReadFile` | R | 6 |
| `WriteFile` | W | 5 |
| `ChangeSettings` | CS | 4 |
| `VisitAnotherDir` | NV | 3 |
| `VisitSysDir` | SV | 2 |
| `ReadSysFile` | SR | 1 |
| `WriteSysFile` | SW | 0 |

The integer mask is packed explicitly, independently of structure layout.
`0b0100000` means W failed; zero means every requested permission is present.
Negative values are interface errors, such as `-EINVAL`, `-EFAULT` or `-ENOMEM`.
An unsuccessful change between named types with identical permission sets can
return `-EACCES`, because there is no missing permission bit to report.

```cpp
int xapi_LiftPermissions(UserType ut);
int xapi_GetCurrentPermissions(UserPermisson *up);
int xapiRequestPermissions(UserPermisson up);
```

`GetCurrentPermissions` returns zero and copies the caller's effective set into
`*up`, or returns a negative error for an inaccessible buffer. Named types use
`art-design/文件权限.csv`: Root/System have all seven rights, Admin has R/W/CS/NV/SV,
and Visitor initially has R/W. Visitor's NV entry is optional and starts disabled.
Custom reads the process-owned `UserInfo.user_prms`.

`LiftPermissions` changes to a lower/equal named grade immediately. For Custom,
a target set contained in the existing set also changes immediately. A named
grade above a named login account's grade fails without a dialog. Other
increases ask for consent in one dialog. Custom comparisons use sets; bits the
login account cannot grant are skipped and returned as failures. Passing Custom
materializes the caller's existing effective set as Custom, without adding rights.
This interface changes software authorization, not CPU privilege level (CPL).

`xapiRequestPermissions` is additive. Only requested N-to-Y bits are considered;
only bits held by the login account can be offered for approval. Each eligible
bit gets a separate dialog, in R/W/CS/NV/SV/SR/SW order. Denial continues to the
next bit. The result reports requested bits still absent, including unavailable,
denied and cancelled bits. Approved bits are ORed into the existing set and the
process becomes Custom. A partial named elevation also becomes Custom.

All calls share one FIFO. A multi-bit call retains its place until all its
confirmations finish. Waiting callers sleep with scheduling enabled. The kernel
owns metadata and authorization; the graphics module receives only a value
snapshot and returns a unique prompt token. Dialogs use a reserved system sheet
above every ordinary/IME layer and below the mouse. The direct framebuffer debug
overlay pauses while authorization requests are outstanding. Keyboard input and global
shortcuts are suppressed while the dialog is visible. Approval requires a fresh
mouse press and release inside the same button; Enter never implicitly approves.
Without an available graphics backend, requests return unfulfilled bits without
waiting indefinitely.

Native mount/umount operations require both CS and NV and a directory strictly
below `/mnt`. The source still needs its ordinary read permission, and IME
protected paths retain their restrictions. `mountiso.elf` requests missing CS/NV
through the same consent API; Visitor without those grants receives EACCES.
File-dialog/profile scopes do not grant mount authority.

All consent dialogs use the default UI vector font and the approving session's
`/users/<username>/settings.json` language (`0` Chinese, `1` English). Each newly
displayed request reloads that preference; missing or invalid settings use Chinese.
Titles, user types, ordinary and special permission explanations, and both buttons
are localized. Program names and paths retain their original text; path wrapping
and ellipsis use measured glyph advances and complete UTF-8 characters.
Regular displays use size 14 body text and size 18 headings with larger line
spacing and buttons. Medium and compact displays use sizes 12/16 and 10/14
respectively, keeping the entire dialog usable down to 480x440.

Every process owns a credential snapshot. Threads share it; fork copies it; exec
retains permissions but invalidates pending consent for the previous image.
Ordinary `xapi_Run` and `xapi_RunArgs`, including file associations, create a new
Visitor owned by the current login account. They do not copy the caller's named
type or previously approved grants. Kernel `create_user_process_from_file`
launches snapshot the current login account, including its Custom permission set;
before login they use Admin rather than the boot-time Root placeholder. Passing
a parent to that kernel function establishes the process relationship without
changing its credential source. A logged-in Visitor or Custom is never forced
to Admin.

`xapi_SpawnInherited(path, argv)` (7499) is a parent-associated, fork/exec-style
spawn. It creates a child with the caller's exact user and permission snapshot
and copies its environment, returning a PID or negative errno. It does not clone
the parent's address space or descriptor table. Like fork/exec, it can preserve
previously approved rights but cannot grant new ones. Actual fork/vfork/execve
retain their existing inheritance behavior.

The native console runtime execs the fixed shell in terminal-host mode. Only
that mode receives a read-only image-loading scope for
`/apps/system/shell/shell.elf`; the scope ends before exec publishes the image
and enters user mode. The console host and application keep the inherited user
and permission set, so Visitor console applications start without requiring NV.
Normal VFS reads of the shell image still require the caller's own permissions.
The shell's NUT command uses ordinary Visitor launch, like its other external
functional commands.

Desktop, Dock, launcher, file manager and the run window use the shared
`xj380_launch_desktop_entry` policy. Only the installed login, desktop, Dock,
control center, launcher, run window, file manager, task manager, network settings
and Pinyin settings components use inherited spawn. Calendar, terminal, About,
screenshot, archive, editor, viewer, calculator and other functional applications
use ordinary Visitor launch even when installed below `/apps/system`. This list
selects a launch route; it does not elevate a Visitor caller. Control-center
instance reuse requires the same owner, named type and effective permission set,
so an ordinary launch cannot reuse a more privileged instance. Kernel shortcuts
still follow the kernel launch rule above.

Login changes invalidate outstanding consent and affect the ceiling for new
requests. They never intersect or revoke existing process permissions. Explicit
`LiftPermissions` downgrades remain intentional replacements. Thread teardown
withdraws and frees its outstanding requests before its TCB is destroyed.

The VFS boundary checks the process-owned effective set on every operation,
including already-open descriptors. Named types use the CSV mapping above;
Custom uses `UserInfo.user_prms`, in R/W/CS/NV/SV/SR/SW order. Later login changes
do not remove a process's existing rights.

Paths are normalized and checked against resolved VFS nodes. Classification is
ordered; permissions for one category do not substitute for another:

| Category | Listing / metadata | File reads | Writes / creation / deletion |
| --- | --- | --- | --- |
| `/users/<process owner>/settings.json` | allowed without a grant | allowed without a grant | CS |
| Any other account's `settings.json` | denied | denied | denied |
| Shared resource prefix `/system/resources` | allowed without a grant | allowed without a grant | W in the executable's own directory; otherwise NV |
| `/etc` and its descendants | allowed without a grant | allowed without a grant | W in the executable's own directory; otherwise NV |
| Linux runtime directories `/lib`, `/lib64`, `/usr/lib`, `/usr/lib64` | allowed without a grant | allowed without a grant | W in the executable's own directory; otherwise NV |
| `/system`, `/EFI`, and their descendants, except the resource prefix above | SV | SR | SW |
| The executable's own directory and descendants | R | R | W |
| Every other path, including `/config` and user data | NV | NV | NV |

`/system/resources` is a literal, case-insensitive prefix exception: all paths
starting with it, even `/system/resources-extra`, allow reading, directory
listing and metadata without R, NV, SV or SR. This applies to Visitor and Custom
with an empty permission set, both in VFS operations and file-access queries;
loading a shared icon never requests a grant. Write, creation and deletion keep
their ordinary W/NV requirements. The future folder-consent hook does not block
public resource or `/etc` reads. `/etc` matches complete path components, so
`/etcetera` keeps the ordinary NV requirement. The process owner's `settings.json`
is also readable without CS, including metadata queries; CS is required only
for changes and deletion. Other accounts' settings remain inaccessible. System
prefixes and application directory boundaries match
whole path components, so `/systematic` is ordinary. Changing cwd never widens
the executable directory. Exec records the resolved image directory; fork copies
it. A read/write open combines the requirements of both operations; a write-only
open never requires read rights.

Creation checks the actual parent, including each newly created intermediate
directory. Symlinks are checked against their resolved targets when used. Hard
links retain the source's authorization checks and cannot cross categories,
including the CS and public-resource boundaries; this also prevents policy loss
after remount. Moving data across categories also requires source read permission,
preventing SW-only moves from exporting system data into an NV directory.
Filesystem backend block I/O uses its scoped
storage service, so W/SW do not implicitly require NV on device nodes. Anonymous
pipes remain outside the mounted pathname tree and work without NV. Applications
cannot rename the `/users` root or account directory roots to escape the CS boundary. Existing IME privacy and
raw-device restrictions still apply.

`permissions_set_folder_policy` reserves a trusted-kernel hook for later
per-directory consent in the NV category. A hook may use the default NV policy,
allow/deny a scoped path, or return `XFD_CONFIRM`. Until a UI handler is installed,
confirmation returns `EAGAIN`; it never silently allows access. Callbacks run
outside spin locks and cannot override the mandatory system, CS or application
category checks. POSIX callers receive `EACCES` for ordinary permission denial.

The account database, authenticated profile initialization and fixed kernel log
append use narrowly scoped kernel services. Profile migration authorizes only
the authenticated account's fixed files and rejects symlinked configuration files;
it cannot read or overwrite system files through a user-controlled alias. These
services do not grant applications raw system rights. Global input settings, wheel settings, clock flushing and power
actions retain their existing CS gate. User preferences stay under `/users/<owner>`;
preferences outside `settings.json` require NV. Alarm persistence reports a failed save instead of claiming
success when user-directory access is denied.

Desktop and Control Center settings readers never save defaults, rewrite settings
or delete legacy files while displaying preferences. Missing keys remain in
memory until an explicit CS-authorized edit. Legacy fallback reads are attempted
only when already authorized, and persistent migration/cleanup stays in the
authenticated login service. Language and other preference readers therefore
work for Visitor and empty Custom permission sets without a consent dialog.

Successful application writes to `/users/<process owner>/settings.json` submit
a trusted Highlight Bar `ALERT`: `系统设置被<application name>修改`. The name and
PID come from the kernel process, captured with the resolved target before I/O;
an app cannot evade attribution by changing its name or renaming the file while
the write completes. Direct writes, partial writes, changed-size truncation and
successful replacement by rename use the same VFS path. Failed/denied writes,
zero-byte writes, unchanged-size truncation and read-only access do not notify.
Authenticated profile initialization/migration is excluded from application notices.
Dock polls settings through read-only descriptors, and SDK `fopen("r"/"rb")`
uses a read-only buffered snapshot. Neither uses the legacy mutable XFILE close
operation, which intentionally writes its snapshot back and therefore counts
as a write. Buffered seek and pushback behavior remain available to readers.

Consecutive mutations by the same PID/name within two seconds merge into one
notice, so truncation and multiple chunks from one save do not flood the bar.
The trusted kernel API emits ALERT even if the writer is Custom/Visitor with
an explicitly granted CS bit. Existing Highlight Bar visibility and priority
rules apply. Queue admission is advisory after the mutation: notification
failure is logged and can be retried by the next write, without changing the
completed write's result or errno. The standalone provider keeps VFS behavior
when no product notification consumer is linked.

`xapi_FileDialog` works without NV/SV/SR. The fixed picker service receives a
kernel-issued metadata browsing capability covering every directory, including
system and other-account paths. This capability permits directory enumeration
and stat, not selected-file content reads, writes, mount operations or raw disk
I/O. Its shared rendering resources use the same public read policy as every
application. Ordinary execution of the picker ELF receives no browsing capability.
Fork and exec clear the capability; the selected path never grants access to the caller.

The caller temporarily authorizes read-only loading of that exact resolved
picker image. Its result travels through an anonymous pipe supplied as child
FD 3 before its first thread runs. There is no `/tmp` result file or writable
namespace exception. Endpoints close on cancellation, loader failure, normal
return and caller-thread teardown. Opening or saving the selected path afterward
continues to check the calling application's own permissions.

## Installed layout

Each staged native application has its own directory, for example
`/apps/system/fmanager/fmanager.elf` and `/apps/builtin/texter/texter.elf`.
The Pinyin engine and settings ELF are parts of one application and share
`/apps/xingji-pinyin/inmeth_pinyin.elf` and `/apps/xingji-pinyin/settings.elf`.
Third-party NUT downloads use `/apps/thirdparty/<name>/<name>.elf`. Launcher,
dock, shell, default file associations, installer payloads and kernel shortcuts
use these paths. Login migrates recognized installed file associations, old
Pinyin registry paths, and relocated background paths without replacing other
user preferences. Native kernel modules live under `/system/mod`, so NV cannot
modify them.

Shared fonts, icons, themes, `foxland/peek.png`, and system-root PNGs are installed
under `/system/resources`. Licenses, documentation and `oslog.log` keep their
system paths. Both full images and installer temporary roots stage the same
resource paths. Source resource directories retain their repository locations.
Rebuild the image/payloads together with the kernel and applications; replacing
only the kernel on an older flat-layout installation does not migrate its files.

Syscall numbers 7496, 7497 and 7498 are reserved for the permission APIs, and 7499
for inherited spawn. The request
wrapper sends a packed mask, rather than relying on small-structure register ABI.
Previously published `xapi_GetCurrentUser` structure layout is unchanged; it now
reports the caller's process identity, not the mutable login account.

Host validation:

```sh
python3 -m unittest discover -s tests -p test_permissions.py
python3 -m unittest discover -s tests -p test_process_launch.py
python3 -m unittest discover -s tests -p test_control_center_singleton.py
python3 -m unittest discover -s tests -p test_image_layout.py
python3 -m unittest discover -s tests -p test_sheet_damage.py
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
```

Runtime validation must cover login/desktop startup, modal placement, fresh-click
handling, two callers queuing, mixed approvals and denials, login changes,
process exit and repeated ordinary application launches. Build success alone
does not validate those interactions.

`tests/vfs_permissions_runtime_probe.cpp` is the VFS QEMU probe. Its header lists
the fixture account and data. It checks private-directory R/W, CS account
isolation, public shared resources, independent SV/SR/SW, inherited descriptors, links,
rename denial without deleting the destination, anonymous pipes, and repeated
application launches. Approve NV, SW and SR in that order; a successful serial
log ends with `VFS_PROBE COMPLETE failures=0 mask=107`.

## Visitor application integration

`xapi_QueryFileAccess` (7500) and `xapi_RequestFileAccess` (7501) classify a
resolved path using the same VFS policy. They return zero, a positive missing
permission mask, or negative errno; neither performs the requested I/O. Path
requests add the resource path to the trusted consent prompt and recheck it
after the response. See `file_access.h` for operation flags.

The native SDK now preflights file and image entry points. Automatic resource
loads ask at most once per missing bit per process; explicit application actions
can retry a refusal with `xj380_ensure_file_access`. The fixed file picker turns
automatic requests off and retains only its existing browsing capability.

See [PERMISSIONS_TESTING.md](PERMISSIONS_TESTING.md) for the full native app audit,
the installed Permission Demo, refusal cases and the manual test matrix.

## Persistent special permissions

`int64_t xapi_RequestSpecialPermission(uint64_t spid)` (7502) returns zero on
approval, `-EACCES` on remembered refusal or unavailable consent, `-EINVAL` for
reserved/unknown IDs, `-ESTALE` for cancelled identity/session state, and a
negative storage errno when the decision cannot be saved. It never returns the
ordinary seven-bit failure mask. The four kernel/SDK copies of
`permission_types.h` define the same ABI.

| ID | Name | Protected operation |
| --- | --- | --- |
| 0 | `XSPT_Zero` | Reserved; requests fail. |
| 1 | `XSPT_ReadPicture` | List, inspect and read the owner's album. |
| 2 | `XSPT_WritePicture` | Create and write album data. |
| 3 | `XSPT_DeletePicture` | Remove album entries, including rename sources. |

The album is `/users/<username>/picture` and all its descendants. The singular
`/user` spelling in the initial header was a typo. These checks override every
ordinary file category, including Root/System and the NV folder-policy hook.
Approval bypasses ordinary R/W/NV requirements inside that album; another
account's album is never included. Delete and write are independent. Moving data
out of an album also requires its read grant; hard links across categories are
refused. Resolved symlinks and hard-link targets retain the normal VFS checks.
The fixed FileDialog's metadata-only browsing exception remains in force;
selecting a path grants no data access. IME private storage, raw-device and
read-only filesystem restrictions still apply.

Identity is the process-owned username plus the full canonical executable path,
not PID, window title, cwd or application directory. Same-path app updates retain
their decisions. Fork and same-image relaunch reuse them; exec of a different
image uses that image's own decisions. Each `(user, executable, spid)` is asked
once, and **both approval and refusal persist**. New decisions require that
the logged-in user match the process owner. Pending ordinary and special
requests share the same topmost, single global FIFO; concurrent identical
requests share one result. Special approval does not change ordinary user type
or file permission bits.

The kernel owns `/system/config/user/<username>/permission.dat`. As explicitly
requested, this component uses that path rather than migrating to `/config`.
Ordinary applications cannot read, forge, remove or relocate this store, even
with SW. The verified previous snapshot is `permission.dat.backup`.

The V1 little-endian file begins with the 96-byte
`SpecialPermissionSettingFileFormat` (`SpecialPremissionSettingFileFormat` is a
compatibility spelling). It contains magic/version, app count, payload length,
generation, checksum, commit marker and exact username. Each application has a
24-byte `SpecialPermissionAppRecord` followed by its NUL-terminated executable
path. Records are unaligned and must be copied before decoding. `Decided` and
`Granted` use `1ULL << spid`; granted bits must be a subset of decided bits.
The limit is 256 applications per account and 4096 bytes per executable path.

Writers verify a backup before updating the primary, invalidate its commit
marker, write the snapshot, and write the nonzero commit marker last. They
publish a new cache only after exact writes and readback validation; native
ext4 is synced before success. Loading checks lengths, counts, duplicate paths,
username, known masks, commit marker and checksum. A damaged primary falls back
to a verified backup; two invalid snapshots return EIO and grant nothing. This
does not claim arbitrary host power-loss durability for FAT drivers.

Login loads the account snapshot; requests also load it lazily. VFS policy uses
only the verified memory cache and does not allocate or call VFS under its cache
spin lock. Live edits to the store are not supported. Offline test resets must
clear both snapshots and reboot a disposable test image. No public revoke API
or permissions-management GUI is added here.

Native file/image SDK preflights request the corresponding special grant when
an album operation needs it. Remembered refusal returns immediately without
another prompt. Direct syscalls stay noninteractive and return EACCES; callers
can explicitly use `xapi_RequestSpecialPermission` first.
