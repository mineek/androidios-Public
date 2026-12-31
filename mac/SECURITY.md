# What a compromised Android system could do on this Mac

**Use Androidios only for images, APKs and Magisk modules you trust.** Keep sensitive accounts out of it. Treat every installation in the same Mac account as sharing the same exposure.

## Trust boundaries

The macOS build runs Android native code inside the AppKit process. It implements Android's filesystem, processes and system calls in user space. There is no separate guest kernel or hypervisor boundary. See [the host](main.m), [boot](../app/Boot.c) and [native execution](../runtime/native/native.c).

Distinguish two cases when deciding what data to trust.

1. **Android is compromised.** Assume the attacker controls the Android system you started. Android root can inspect and change app data, capture input sent to Android, impersonate its UI, change Android settings and persist changes across launches. A malicious system can do this even with Magisk off. The normal Android filesystem view is rooted in the selected system. Android UID 0 does not grant administrator privileges on macOS.
2. **The Androidios process is compromised.** Because native code and the host share one process, plan for the loss of everything the app can reach. The other systems have separate directories, but share a macOS identity, container and permissions. App Sandbox is the outer OS boundary. This assessment does not establish that an Android app can take over the host process or escape the sandbox.

## What to plan for

| Resource | Potential impact |
| --- | --- |
| Android data | A compromised system can read, change or erase that system's files and use its signed-in accounts. It can observe anything you type or paste into Android. |
| Other Androidios installations | With process-level access, assume all installations, app-managed WebKit data, logs and translation caches could be read, corrupted or deleted. Switching systems or unchecking Magisk would leave that data in place. |
| Mac files | The process has read/write access to its container. The open panels grant read access to selected files such as GSIs and APKs. Treat selected content as disclosed. The signed app has no blanket Downloads or home-folder entitlement. |
| Network | Android shares host networking. Assume it can send accessible data out, contact services on the Mac's localhost and reach network peers where permitted. The app can accept incoming connections, subject to macOS and firewall policy. The bundled ADB configuration uses loopback. That restriction is specific to ADB and a compromised guest can change its own services. |
| Availability | Android workloads can consume CPU, GPU time, memory, bandwidth and free disk space or crash the app. Android's reported resources are not hard host quotas. |
| Other Mac applications and devices | The build has no camera, microphone, system automation or broad file-access entitlements. It does not grant macOS root, Full Disk Access, Accessibility or unrestricted access to other apps' private data. Additional user approvals and other system permissions can change exposure. |

The network permissions allow both [outgoing](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.network.client) and [incoming](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.network.server) connections. Apple documents [container and file access](https://developer.apple.com/documentation/security/accessing-files-from-the-macos-app-sandbox) and [macOS privacy controls](https://support.apple.com/guide/security/controlling-app-access-to-files-secddd1d86a6/web). The actual permissions on a particular Mac also depend on its privacy settings and active file grants.

## Practical precautions

- Use a disposable Android account. Keep backups outside the app container. Do not mix sensitive and experimental installations in the same Mac account.
- Keep Magisk and USB debugging off unless you need them. Review Magisk Superuser grants and modules. Previously installed modules and settings remain when Magisk is disabled.
- Require authentication on development services even when they listen only on localhost. Decline unnecessary Mac privacy prompts. For genuinely hostile images, use a dedicated disposable environment with isolated storage and networking.
- If compromise is suspected, quit Androidios and stop using all of its installations. From a trusted device, revoke sessions for accounts used in Android and change exposed passwords. Preserve evidence if needed. Rebuild the app and its container from trusted sources before reuse. Reinstalling the app alone can retain container data.

## Scope and reproducibility

This is a defensive review of the Apple silicon AppKit host, its guest integrations and the signed local build. The build is ad hoc signed with App Sandbox enabled, without Hardened Runtime or notarization. The review did not test sandbox escapes or inspect private Mac files, account contents or network peers. It cannot certify containment.

Inspect the built artifact from the repository root with

    codesign --verify --deep --strict build/mac/Androidios.app
    codesign -dv --verbose=3 build/mac/Androidios.app
    codesign -d --entitlements :- build/mac/Androidios.app

[The Mac tests](../tests/mac.py) check the signed entitlements against the four expected permissions in [App.entitlements](App.entitlements). Enabling Magisk changes the guest filesystem through [gsi_root](../app/Gsi.c) and starts [the bundled guest integration](../image/overlay/vendor/etc/ios/root.sh). It requests no extra macOS permissions.
