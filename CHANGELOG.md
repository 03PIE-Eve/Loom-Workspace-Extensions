# Workspace Extensions

## 2.2.3

- Recheck GitHub sign-in when a release request returns 401. A delayed reply from an older window can no longer delete a newer saved login.
- Keep the account during network outages, rate limits and avatar failures. Retry temporary failures during device authorization within the time limit.
- Keep the current account when switching is cancelled. If Windows cannot save the newly confirmed account, allow another confirmation attempt.

## 2.2.2

- Review the effect of each update, including loaded versions that will change only after restart. Fix a misleading missing-package warning after reinstalling a different version with settings retained.
- Relay suite previews and confirmed operations through the host's ownership checks. Block reentrant writes and manager retirement until the last operation settles.
- Retain the 2.2.1 download timeout fixes. Build against Workbench SDK 2.2.7 with contract 9 and PluginRuntime SDK 1.0.0.

## 2.2.1

- Read only the remaining release bytes at the end of a download. A complete file can be verified even if the server leaves the connection open without a Content-Length header.
- Give slow Windows connections more time to download GitHub release assets. Retry installer and plugin downloads up to twice on WinHTTP timeout 12002.
- Discard partial data before each retry. Preserve cancellation, redirect checks, the overall time limit and size and SHA-256 verification.
- Explain persistent timeouts and how to get the file manually. Keep Workbench SDK 2.2.0 and bundle contract 9.

## 2.2.0

- Build the workspace extension manager with Workbench SDK 2.2.0, PluginRuntime SDK 1.0.0 and bundle contract 9.

## 2.1.0

- Submit all seven workspace actions to the host. Show installation, enablement, running version, update progress and resource state from the same snapshot.
- Use the private inputs.v8 and session.v5 bindings from Workbench SDK 2.1.0. Install this package with Loom 2.1.0.

## 2.0.0

- Let the host own the catalog, workspace session, driver and registered runtimes. Reattach the manager without replaying the workspace.
- Show the scope of an eligible update and reject stale confirmations before switching native versions.
- Build against Workbench SDK 2.0.0 and contract 8.

## 1.1.0

- Review required and optional companion packages when installing from a local directory or GitHub. Reuse compatible installations and publish selected packages together after the workspace accepts the changes.
- Require the Workbench SDK 1.1.0 and contract 7 for the native service.

## 1.0.2

- Let compatible extensions delete their local data and clear their configuration from every managed workspace during manual uninstall.

## 1.0.1

- Install a verified update for older business packages after confirming the GitHub repository and checking the installed package's provenance.
- Save the removal of workspace instances and exclusive module declarations when uninstalling an extension. Keep shared declarations and surviving instances available.

## 1.0.0

- Manage installed extensions and review packages from local files and GitHub Releases.
- Connect GitHub accounts through the host distribution, verify release assets, and stage workbench updates.
- Build the service against Workbench SDK 1.0.0 and contract 6.
