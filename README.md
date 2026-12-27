# Workspace Extensions

Workspace Extensions reviews local and GitHub Release packages and provides workspace and display-language actions. The Workbench host owns the installed catalog, registered runtimes and configuration session. Stopping the manager invalidates its controls. A new manager binds to the same workspace without replaying the initial configuration.

Build this source revision with the matching [Loom host](https://github.com/03PIE-Eve/Loom/blob/main/docs/independent-host.md). The private manager bindings are inputs.v8 and session.v5. The manager reads a snapshot and submits reviewed requests for installation, enablement, disablement, recreation, update, uninstall and failure recovery. The host retains the operation ID and completion receipt across manager sessions, and owns catalog writes and rollback.

For a single business or service package, a newer version can replace a resident runtime when both versions declare `replaceWhenIdle` and agree on identity, source, contract and state transfer. Selecting an older local version takes effect on restart. The preview records the affected runtime and configuration state through a host fingerprint. The manager rejects an outdated confirmation and requests a new preview. If the host declines replacement, the manager leaves the installed version intact.

[Companion installation](docs/linked-installation.md) uses the selected package's `companions` metadata. Place local packages in the same folder. Online previews check each companion's immutable GitHub release against its declared module, repository ID, version range and Workbench contract. Each installed package retains an independent lifecycle.

## Build

Use CMake 3.21 or later, Ninja, Qt 5.15.2 for MSVC x64, and an installed Workbench SDK 2.2.7 (PluginRuntime SDK 1.0.0, bundle contract 9), built with the same MSVC version and Release configuration. In an x64 Visual Studio Developer PowerShell, set the two paths to your installations.

```powershell
$env:PLUGIN_RUNTIME_WORKBENCH_SDK = 'D:/sdk/plugin_runtime-workbench'
$env:PLUGIN_RUNTIME_QT5152_ROOT = 'E:/Qt/5.15.2/msvc2019_64'
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
```

The GitHub client tests use fixtures and a local HTTP server. Native integration tests supply host inputs and leave the real GitHub OAuth client unconfigured.

## GitHub account connection

The workbench provides the public GitHub OAuth Client ID from its distribution configuration. For a branded distribution, register a GitHub OAuth App with Device Flow enabled and configure its public Client ID in the host. The authorization screen uses the name, homepage and icon stored in GitHub. Distributions with an empty Client ID query public releases anonymously. The service requests public access and stores the user’s token in Windows Credential Manager. It uses the token for release metadata on `api.github.com`.

With account selection, the user chooses a GitHub account and completes device authorization in their browser. The service verifies the returned identity before presenting it for confirmation. The confirmed credential replaces the current connection after it is saved. The public avatar downloads separately from the GitHub avatar CDN.

The credential is shared by windows using the same GitHub OAuth Client ID under one Windows user. A rejected metadata request triggers one verification against the authenticated user endpoint. Only a confirmed rejection of the same saved credential clears it. Network failures and rate limits leave the login intact. A delayed response in an old window cannot delete a newer saved login. See [connection and recovery](docs/github-connection.md).

Verify browser authorization and platform update checks with the intended host distribution before publishing.

## Update execution

### Platform release identity

Workbench contract 9 supplies the repository ID and stable distribution ID. The client reads and verifies a platform manifest identified by its release media type. It then locates the matching Windows installer by byte count and SHA-256 within the same immutable release. The platform and plugin entry points manage their own staging paths. Plugin packages carry their Workbench SDK version and contract.

Release discovery uses one metadata worker and shares GitHub caching and rate limits with the transfer workers. Up to three downloads can run concurrently, each in its own staging directory. Package review and installation return to the workbench owner thread. The launcher persists each reviewed bundled update and applies the staged set when the workbench restarts.

### Windows download timeouts

Binary requests allow 15 seconds each for name resolution, connection and sending, and 30 seconds per receive. When WinHTTP reports timeout 12002 while downloading an installer or plugin package, the worker makes up to two more attempts within the original ten-minute budget. Each attempt starts at the verified release URL, follows only approved redirects and resets byte progress. The worker discards partial data and verifies the declared size and SHA-256 before publishing a file. Cancellation, HTTP failures, invalid redirects and verification errors stop the transfer immediately. API queries and sign-in keep their existing timeouts.

If an older updater repeatedly times out, quit Loom, download the Windows installer and its checksum from the [official release](https://github.com/03PIE-Eve/Loom/releases/latest), verify the SHA-256 and run the installer in the existing installation directory. Check the installed version under **Help → About Loom**.

### Cancellation and shutdown

GitHub release and avatar workers use asynchronous WinHTTP requests. On cancellation the worker closes the request and waits for outstanding callbacks before releasing buffers. Both clients keep their own response policies.

## GitHub Release

Use a tag matching the plugin version in `CMakeLists.txt`, such as `v2.2.3`. Attach `plugin_runtime_workspace_extensions.pluginpkg` and `plugin-release.json` from `build/msvc-release/bin/system/packages/` before publishing an immutable Release. The generated manifest records the exact archive digest and the installed Workbench SDK version and bundle contract. Keep both filenames as generated.

If you cannot upload from the build machine, run **Stage release assets** on `main` with the `plugin-release-assets` artifact ID and the ID of a draft targeting the same commit. The shared [Loom upload workflow](https://github.com/03PIE-Eve/Loom/blob/sdk-v2.0.0/.github/workflows/stage-release.yml) checks both attachments without granting write access to package builds. It leaves publication to the release owner.

## License

First-party code uses the [MIT License](LICENSE). The packaged extension includes its license text.
