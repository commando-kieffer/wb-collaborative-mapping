# CK Collaborative Mapping

Several people map the same world at the same time in Arma Reforger Workbench.
You lock a layer, you work in it, and everyone else receives your changes.

```
World Editor plugin  <-- NET API (localhost) -->  client (Python)  <-- wss, TLS 1.3 -->  server (Python)
```

The plugin does the editor work. The client is a small background program that the
plugin starts for you: Workbench scripts cannot open WebSockets or sign with Ed25519.

## Each mapper, once

Needed: Windows, Arma Reforger Tools, [Git](https://git-scm.com/download/win) and
[Python 3.10 or newer](https://www.python.org/downloads/).

The plugin goes **inside your mapping project**, at its root: Workbench only compiles
scripts found in the project's own `Scripts` folder.

1. In the Workbench launcher, create an empty project, then close Workbench.
2. In a Command Prompt, pull the plugin into that project (`<repo>` is the address
   of this repository). `git clone` refuses a folder that is not empty, hence:

   ```
   cd /d "%USERPROFILE%\Documents\My Games\ArmaReforgerWorkbench\addons\<your project>"
   git init -b main
   git remote add origin <repo>
   git fetch origin
   git checkout -t origin/main
   Tools\setup.bat
   ```

   The last line installs the Python packages into `%USERPROFILE%\.ckcollab` and
   prints your public key.
3. Send the `ssh-ed25519 ...` line to the server administrator.
4. Open the project, and in **Workbench > Options** tick **Enable net API**.

The plugin is then in the World Editor under **Plugins > CK Collab**.

To update: `git pull` in the project folder, then restart Workbench. Git only tracks
the plugin there, not your project's files.

To print your key again, from the project folder:

```
"%USERPROFILE%\.ckcollab\venv\Scripts\python.exe" Tools\collab_client.py keygen
```

It is the only key the server accepts for CK Collab, not your SSH key for GitHub or
for the VPS. The private part is `%USERPROFILE%\.ckcollab\id_ed25519`: never send it.

## Try it on one computer

1. **Plugins > CK Collab > My public key** (wait for the installation).
2. **Local server - authorise my key**.
3. **Local server - start** (keep the window open).
4. Open your world, then **Host a new session**.
5. **Show the session ID**: six characters, also copied to your clipboard.

## Working together

The person who did the initial setup uses **Host a new session**: the objects and
layers of the current sub-scene are uploaded, and the server gives the session a
**six-character ID**. Give it to the others (**Show the session ID**). The ID stays
the same for as long as the session exists on the server, so you can all come back
to it later, with or without the host.

Everyone else needs the same world first: a sub-scene with the **same file name**,
the same parent world and the same addon dependencies. Send them the world folder
to copy into their project. They then use **Join a session...** with the same
server and the ID. Their copy is made to match the server. If that would delete
many local objects, nothing happens: check that the right world is open, then use
*Resync from server* to discard them. The host can tick *overwrite* when joining to
replace the server copy with their world instead.

| Menu entry (Plugins > CK Collab) | What it does |
|---|---|
| Host a new session | Uploads the open world and creates a session ID |
| Join a session... | Joins with the ID the host gave you |
| Show the session ID | Shows the ID and copies it |
| Rejoin the last session | Same server and ID as last time |
| *Make a layer active* in the editor | Locks it for you. The one you held is released. |
| Lock a layer... (Ctrl+Alt+L) | Same, from a list that shows who holds what |
| Lock the active layer | For a layer that is already active (after joining or releasing) |
| Release my layer (Ctrl+Alt+U) | Sends your last changes and frees the layer |
| Status | Who is connected, who holds what |
| Resync from server | Makes your world match the server again |
| Leave the session | Releases your layer and unlocks all layers |

* A lock covers the layer and its sub-layers. All other layers are read only, except
  the parents of a sub-layer you hold (Workbench would otherwise lock yours too):
  changes made directly in them are not shared.
* If someone else holds the layer you make active, the editor goes back to yours.
* Nobody can take a lock from someone else, not even the host or an administrator.
* Save your world as usual. The server keeps its own copy of the project.
* **Terrain is read only.** One person owns it. A session never sends or changes
  terrain: if it changes, its owner shares the new world files. The plugin cannot
  disable the terrain tool, so do not sculpt or paint during a session.
* If your connection drops, your lock is kept for 90 seconds. What you did meanwhile
  is sent when you come back, unless someone else took the layer.

## Server

Limits: 5 sessions running at once, 10 users per session.

### Users

```
start-server.bat add-user alice "ssh-ed25519 AAAA..."          (--admin for administrators)
start-server.bat list-users
start-server.bat remove-user alice
start-server.bat list-sessions              (to find a lost session ID)
```

On Linux the command is `sudo ckcollab ...`. Removing a user disconnects them.

### Ubuntu 24.04 VPS

Get the `Tools` folder onto the VPS (clone the repository there, or `scp -r` the
folder), then from inside it:

```
sudo bash deploy/install-ubuntu.sh your.domain.or.ip
sudo ufw allow 8765/tcp                                   # if ufw is active
sudo ckcollab add-user alice "ssh-ed25519 AAAA..." --admin
```

Also open TCP 8765 in your host's firewall panel if it has one. A second argument
to the script picks another port (above 1023). To update, run the script again on
the new files: the service restarts, locks are dropped, the data stays.
Service log: `journalctl -u ckcollab -f`.

It installs a systemd service on port 8765 and prints the **certificate fingerprint**.
Give the address (`wss://your.domain.or.ip:8765`) and the fingerprint to your mappers:
they enter both when they host or join. A certificate signed by a public
authority also works (`--cert`, `--key` on `collab_server.py run`); then leave the
fingerprint empty.

Data is in `/var/lib/ckcollab`: back up that folder.

## Security

* TLS 1.3 only. The client checks the server certificate before sending anything.
* Each user signs a fresh server challenge with their Ed25519 key. The signature is
  bound to the server certificate, so it cannot be replayed to another server.
* Only public keys are on the server. Before authentication, messages are limited
  to 4 KB.
* To get into a session you need an authorised key **and** its ID. Any authorised
  user can host a new one. Ten wrong IDs block further tries for ten minutes.
* The server checks locks: changes to a layer you do not hold are rejected.
* The Workbench NET API has no authentication of its own. It listens on your own
  computer only; keep it that way.

## Bandwidth

Only changed objects are sent, as the difference from their prefab: a placed prefab
is a few short lines. Large pastes are cut into batches (400 objects or 512 KiB) and
compressed, and the client slows down or speeds up (1 to 10 s) with the activity.

## Not synchronised

* Terrain (height map, surface painting): read only by design.
* Entities in other sub-scenes, including the parent world.
* Renaming or deleting layers.
* Generators (forest, road, prefab generators) have not been tested.
* Ctrl+Z is local and may revert changes received from others: use *Resync*.

## Development

Server and client tests (no Workbench needed):

```
cd Tools
python -m unittest discover -s tests
```

In Workbench, **Plugins > CK Collab > Self test** checks the editor behaviour the
synchronisation relies on. Run it in a throwaway world: it creates and removes
objects. Logs: `client.log` in `Documents\My Games\ArmaReforgerWorkbench\profile\CKCollab`,
`%USERPROFILE%\.ckcollab\client-errors.log`, and `server.log` in the server data folder.
