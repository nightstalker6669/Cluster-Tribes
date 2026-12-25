# Cluster Tribes

Cluster Tribes is an ARK: Survival Ascended server plugin that lets players keep their tribe membership and roles when they travel between maps in the same cluster. When a known member arrives on a fresh map, the plugin can create the tribe there and add the survivor automatically.

Each map uses its own native ARK tribe ID for structure and tame ownership. The plugin links those IDs to a shared roster in MariaDB. Structures and tames stay on their respective maps, where ARK applies local tribe permissions. ARK's existing cluster system handles survivor, inventory, and creature transfers.

## Features

- Synchronizes tribe names, membership, owner and admin roles, and rank settings.
- Creates the local tribe on first arrival or lets an admin link an existing local tribe.
- Uses native ARK tribe actions for invitations and membership changes. Shared tribe invitations require an owner or admin.
- Reports roster connection status and flags conflicting local memberships for review.

Automatic first arrival, the owner role, and return to an existing tribe were verified in a live Island–Center round trip. Four dedicated maps have been run against the same shared roster.

## Requirements

- An ARK: Survival Ascended dedicated server cluster with [AsaApi](https://github.com/ArkServerApi/AsaApi) 2.11. The Windows x64 DLL also runs on a Linux AMP host using the Windows server under Wine.
- Python 3 with the pinned dependencies in [service/requirements.txt](service/requirements.txt).
- A dedicated MariaDB database and a runtime account with `SELECT`, `INSERT`, `UPDATE`, and `DELETE` on that database.
- Game servers that can reach the roster service through `127.0.0.1`. On AMP with containers, use host networking so the game processes can reach the host's loopback listener.

## Build

Build with the [AsaApi 2.11 SDK and import library](https://github.com/ArkServerApi/AsaApi/releases/tag/2.11), [fmt 11.2.0](https://github.com/fmtlib/fmt/releases/tag/11.2.0), and the MSVC x64 C++20 toolchain. The SDK path is the SDK checkout's `AsaApi/Core/Public` directory.

From a Visual Studio Developer PowerShell:

```powershell
./build.ps1 -Sdk C:/sdk/AsaApi/Core/Public -AsaApiLibrary C:/asa-release/Lib/AsaApi.lib -Fmt C:/fmt/include -Output C:/cluster-tribes-build
```

On Linux, run the same compilation with the x64 `cl` wrapper from [msvc-wine](https://github.com/mstorsjo/msvc-wine). Set `SDK`, `ASA_LIB`, `FMT`, and `PROJECT` to the matching SDK, import library, fmt include directory, and repository paths. Run from a separate build directory.

```sh
cl /nologo /std:c++20 /EHsc /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /LD /Zi /O2 \
  "/I$SDK" "/I$SDK/API/UE" "/I$SDK/API/UE/Windows" "/I$FMT" \
  "$PROJECT/src/plugin.cpp" "$PROJECT/src/transport.cpp" \
  /link /DEBUG /INCREMENTAL:NO /OUT:ClusterTribes.dll "$ASA_LIB" winhttp.lib ole32.lib
```

## Set up a cluster

1. Back up the worlds and existing tribe data. Create a dedicated database and apply [migrations/001_initial.sql](migrations/001_initial.sql) to it.
2. Copy [config/service.example.json](config/service.example.json) to a private path. Set the database connection and a distinct random hex token of at least 32 characters for each map. Use lowercase map keys such as `island` and `center`.
3. Install and start the roster service. Keep its configuration and credentials outside the checkout.

   ```sh
   python3 -m venv .venv
   .venv/bin/python -m pip install -r service/requirements.txt
   .venv/bin/python service/server.py /path/to/private/service.json
   ```

4. On each game server, place the built `ClusterTribes.dll`, [PluginInfo.json](config/PluginInfo.json), and a private `config.json` based on [config/plugin.example.json](config/plugin.example.json) in `ShooterGame/Binaries/Win64/ArkApi/Plugins/ClusterTribes/`. Match the map key, token, and port to the service configuration. Start ARK through AsaApiLoader.
5. Check `ClusterTribes.Admin status` over RCON while the sample configuration is paused. For an existing tribe, seed its roster from the source map and review any existing destination tribes before linking them. Fresh destinations can create their local tribes as members arrive.
6. Use `ClusterTribes.Admin resume` on each ready map. Set `"paused": false` in each plugin configuration to start syncing automatically on later server restarts.

To seed an existing tribe, save a private JSON file with the source `map`, its native tribe ID as `local_id`, and a `roster` object. The roster contains `name`, `ranks`, and `members` keyed by lowercase EOS account ID. Each member has a native survivor ID under `survivor`, a `role` of `owner`, `admin`, or `member`, and a `rank` of `255` for unassigned or an index into `ranks`. Supply the actual rank definitions for a tribe that uses custom ranks.

```sh
.venv/bin/python service/server.py /path/to/private/service.json --seed /path/to/private/seed.json
```

## Commands

Players can type `/ctstatus` in chat to see their shared tribe and the sync status.

| RCON command | What it does |
| --- | --- |
| `ClusterTribes.Admin status` | Shows the sync and service connection status, shared tribe IDs, roster revisions, and current map's local IDs. A local ID of `null` means that tribe has yet to be linked on this map. |
| `ClusterTribes.Admin pause` | Pauses synchronization for the running server process. |
| `ClusterTribes.Admin resume` | Resumes synchronization for the running server process. |
| `ClusterTribes.Admin preview <shared-id> <local-id>` | Looks up an existing local tribe and displays its member count before linking. |
| `ClusterTribes.Admin link <shared-id> <local-id>` | Requests a binding to an existing local tribe. Pause synchronization first and review the tribe's local asset ownership. |
| `ClusterTribes.Admin prepare <shared-id>` | Requests creation and binding of an unbound tribe on this map. Requires paused synchronization and a connected roster service. |
| `ClusterTribes.Admin retry <local-id>` | Clears the local conflict flag for rechecking after an admin resolves the underlying issue. |

Check the plugin log for the result of asynchronous `link` and `prepare` requests. The `paused` setting in the plugin's `config.json` controls its state at startup.

## Testing and rollback

Run the integration test against a separate MariaDB schema and roster service configured with the `island` and `extinction` map keys. It exercises authentication, concurrent reservations, bindings, roster revisions, and member removal.

```sh
PYTHONPATH=service .venv/bin/python tests/integration.py /path/to/private/test-service.json
```

For rollback, pause synchronization, stop the affected games, and restore matching world and roster database backups if you need to undo saved membership changes.
