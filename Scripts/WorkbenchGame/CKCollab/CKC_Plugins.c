#ifdef WORKBENCH
//! Menu entries: World Editor > Plugins > CK Collab
class CKC_Tools
{
	static const string TITLE = "CK Collab";

	//------------------------------------------------------------------------------------------------
	//! \return Windows path of a file of the Tools folder shipped with the addon, empty if not found
	static string FindTool(string file)
	{
		array<string> loaded = {};
		GameProject.GetLoadedAddons(loaded);
		foreach (string guid : loaded)
		{
			if (GameProject.IsVanillaAddon(guid))
				continue;

			string fileSystem = SCR_AddonTool.ToFileSystem(GameProject.GetAddonID(guid));
			string absolute;
			if (!fileSystem.IsEmpty() && Workbench.GetAbsolutePath(fileSystem + "Tools/" + file, absolute, true))
			{
				absolute.Replace("/", "\\");
				return absolute;
			}
		}

		Workbench.Dialog(TITLE, "Tools/" + file + " was not found in the loaded addons.");
		return string.Empty;
	}

	//------------------------------------------------------------------------------------------------
	//! Starts the background client. Harmless if it is already running.
	static void StartClient()
	{
		string batch = FindTool("start-client.bat");
		if (!batch.IsEmpty())
			Workbench.RunCmd("cmd /c \"\"" + batch + "\"\"", false);
	}

	//------------------------------------------------------------------------------------------------
	static string ReadFile(string name, notnull array<string> lines)
	{
		FileHandle file = FileIO.OpenFile(CKC_Session.DIRECTORY + "/" + name, FileMode.READ);
		if (!file)
			return string.Empty;

		string line;
		while (file.ReadLine(line) >= 0)
		{
			lines.Insert(line);
		}

		file.Close();
		if (lines.IsEmpty())
			return string.Empty;

		return lines[0];
	}

	//------------------------------------------------------------------------------------------------
	static bool WriteFile(string name, notnull array<string> lines)
	{
		FileIO.MakeDirectory(CKC_Session.DIRECTORY);
		FileHandle file = FileIO.OpenFile(CKC_Session.DIRECTORY + "/" + name, FileMode.WRITE);
		if (!file)
			return false;

		foreach (string line : lines)
		{
			file.WriteLine(line);
		}

		file.Close();
		return true;
	}

	//------------------------------------------------------------------------------------------------
	static string PublicKey()
	{
		array<string> lines = {};
		return ReadFile("pubkey.txt", lines);
	}

	//------------------------------------------------------------------------------------------------
	static bool OnlyContains(string text, string allowed)
	{
		for (int i = 0, length = text.Length(); i < length; i++)
		{
			if (!allowed.Contains(text.Substring(i, 1)))
				return false;
		}

		return !text.IsEmpty();
	}

	//------------------------------------------------------------------------------------------------
	//! \return the editor API when a session is running, else null after telling why
	static WorldEditorAPI RequireSession()
	{
		WorldEditorAPI api = CKC_Session.GetApi();
		if (api && CKC_Session.IsConnected())
			return api;

		Workbench.Dialog(TITLE, "No session is running.\nHost or join a session first (see 'Status').");
		return null;
	}
}

//------------------------------------------------------------------------------------------------
class CKC_HostDialog
{
	[Attribute(desc: "Server address")]
	string m_sServer;

	[Attribute(desc: "Certificate fingerprint of a remote server (leave empty for a server on this computer)")]
	string m_sFingerprint;

	//------------------------------------------------------------------------------------------------
	[ButtonAttribute("Cancel")]
	protected bool ButtonCancel()
	{
		return false;
	}

	//------------------------------------------------------------------------------------------------
	[ButtonAttribute("Host", true)]
	protected bool ButtonHost()
	{
		return true;
	}
}

//------------------------------------------------------------------------------------------------
class CKC_JoinDialog
{
	[Attribute(desc: "Server address")]
	string m_sServer;

	[Attribute(desc: "Session ID given by the host (6 characters)")]
	string m_sSessionId;

	[Attribute(desc: "Host only: replace the server copy with the world open here")]
	bool m_bOverwrite;

	[Attribute(desc: "Certificate fingerprint of a remote server (leave empty for a server on this computer)")]
	string m_sFingerprint;

	//------------------------------------------------------------------------------------------------
	[ButtonAttribute("Cancel")]
	protected bool ButtonCancel()
	{
		return false;
	}

	//------------------------------------------------------------------------------------------------
	[ButtonAttribute("Join", true)]
	protected bool ButtonJoin()
	{
		return true;
	}
}

//------------------------------------------------------------------------------------------------
//! What to prefill: the session being connected to, else the last one that worked
class CKC_Previous
{
	string m_sServer = "wss://127.0.0.1:8765";
	string m_sSessionId;
	string m_sFingerprint;

	//------------------------------------------------------------------------------------------------
	void CKC_Previous()
	{
		array<string> lines = {};
		CKC_Tools.ReadFile("session.txt", lines);
		if (lines.IsEmpty())
			CKC_Tools.ReadFile("last-session.txt", lines);

		foreach (string line : lines)
		{
			int separator = line.IndexOf("=");
			if (separator < 1)
				continue;

			string key = line.Substring(0, separator);
			string value = line.Substring(separator + 1, line.Length() - separator - 1);
			if (key == "server")
				m_sServer = value;
			else if (key == "session")
				m_sSessionId = value;
			else if (key == "fingerprint")
				m_sFingerprint = value;
		}
	}

	//------------------------------------------------------------------------------------------------
	static bool WorldOpen()
	{
		if (CKC_Session.GetApi() && SCR_WorldEditorToolHelper.IsWorldLoaded())
			return true;

		Workbench.Dialog(CKC_Tools.TITLE, "Open your world in the World Editor first.");
		return false;
	}

	//------------------------------------------------------------------------------------------------
	//! Writes the request the client acts on, and makes sure the client runs
	static void Connect(string server, string fingerprint, string request)
	{
		array<string> session = {};
		session.Insert("server=" + server);
		session.Insert("fingerprint=" + fingerprint);
		session.Insert(request);
		CKC_Tools.WriteFile("session.txt", session);
		CKC_Tools.StartClient();
		Print("CK Collab: connecting to " + server + " - see Plugins > CK Collab > Status");
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Host a new session", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF0C0)]
class CKC_HostPlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (!CKC_Previous.WorldOpen())
			return;

		CKC_Previous previous = new CKC_Previous();
		CKC_HostDialog dialog = new CKC_HostDialog();
		dialog.m_sServer = previous.m_sServer;
		dialog.m_sFingerprint = previous.m_sFingerprint;
		if (!Workbench.ScriptDialog(CKC_Tools.TITLE, "Upload this world as a new session. You get an ID to give to the others: see 'Show the session ID'.", dialog))
			return;

		if (dialog.m_sServer.IsEmpty())
		{
			Workbench.Dialog(CKC_Tools.TITLE, "A server address is needed.");
			return;
		}

		CKC_Previous.Connect(dialog.m_sServer, dialog.m_sFingerprint, "create=1");
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Join a session...", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF2F6)]
class CKC_JoinPlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (!CKC_Previous.WorldOpen())
			return;

		CKC_Previous previous = new CKC_Previous();
		CKC_JoinDialog dialog = new CKC_JoinDialog();
		dialog.m_sServer = previous.m_sServer;
		dialog.m_sSessionId = previous.m_sSessionId;
		dialog.m_sFingerprint = previous.m_sFingerprint;
		if (!Workbench.ScriptDialog(CKC_Tools.TITLE, "Join a session with the ID its host gave you.", dialog))
			return;

		if (dialog.m_sServer.IsEmpty() || dialog.m_sSessionId.IsEmpty())
		{
			Workbench.Dialog(CKC_Tools.TITLE, "A server address and a session ID are needed.");
			return;
		}

		string request = "session=" + dialog.m_sSessionId;
		if (dialog.m_bOverwrite)
			request += "\noverwrite=1";

		CKC_Previous.Connect(dialog.m_sServer, dialog.m_sFingerprint, request);
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Rejoin the last session", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF2F1)]
class CKC_RejoinPlugin : WorkbenchPlugin
{
	override void Run()
	{
		array<string> session = {};
		CKC_Tools.ReadFile("last-session.txt", session);
		if (session.IsEmpty())
		{
			Workbench.Dialog(CKC_Tools.TITLE, "No previous session: host or join one first.");
			return;
		}

		CKC_Tools.WriteFile("session.txt", session);
		CKC_Tools.StartClient();
		Print("CK Collab: rejoining - see Plugins > CK Collab > Status");
	}
}

//------------------------------------------------------------------------------------------------
class CKC_IdDialog
{
	[Attribute(desc: "Already copied to the clipboard")]
	string m_sSessionId;

	[ButtonAttribute("Close", true)]
	protected bool ButtonClose()
	{
		return true;
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Show the session ID", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF292)]
class CKC_SessionIdPlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (!CKC_Session.IsConnected() || CKC_Session.s_sSessionId.IsEmpty())
		{
			Workbench.Dialog(CKC_Tools.TITLE, "There is no session ID yet: host or join a session, then try again in a few seconds (see 'Status').");
			return;
		}

		System.ExportToClipboard(CKC_Session.s_sSessionId);
		CKC_IdDialog dialog = new CKC_IdDialog();
		dialog.m_sSessionId = CKC_Session.s_sSessionId;
		Workbench.ScriptDialog(CKC_Tools.TITLE, "Give this ID to the people who should join.", dialog);
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Lock a layer...", shortcut: "Ctrl+Alt+L", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF023)]
class CKC_LockPlugin : WorkbenchPlugin
{
	override void Run()
	{
		WorldEditorAPI api = CKC_Tools.RequireSession();
		if (!api)
			return;

		array<string> layers = {};
		CKC_Session.Layers(api, layers);

		array<string> labels = {};
		foreach (string layer : layers)
		{
			string holder;
			foreach (string locked, string user : CKC_Session.s_mLocks)
			{
				if (CKC_Session.Covers(locked, layer) || CKC_Session.Covers(layer, locked))
					holder = user;
			}

			if (holder.IsEmpty())
				labels.Insert(layer);
			else if (holder == CKC_Session.s_sMe)
				labels.Insert(layer + "   (yours)");
			else
				labels.Insert(layer + "   (locked by " + holder + ")");
		}

		array<int> selected = {};
		api.ShowItemListDialog(CKC_Tools.TITLE, "Layer to work on. The one you hold now is released.", 420, 500, labels, selected, 0);
		if (selected.IsEmpty())
			return;

		CKC_Session.Command("lock\t" + layers[selected[0]]);
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Lock the active layer", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF084)]
class CKC_LockActivePlugin : WorkbenchPlugin
{
	override void Run()
	{
		WorldEditorAPI api = CKC_Tools.RequireSession();
		if (api)
			CKC_Session.Command("lock\t" + CKC_Session.ActiveLayer(api));
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Release my layer", shortcut: "Ctrl+Alt+U", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF09C)]
class CKC_ReleasePlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (CKC_Tools.RequireSession())
			CKC_Session.Command("release");
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Status", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF05A)]
class CKC_StatusPlugin : WorkbenchPlugin
{
	override void Run()
	{
		string text;
		if (!CKC_Session.IsConnected())
		{
			text = "The client is not talking to Workbench.\n\n";
			text += "Host or join a session. If it stays like this, check that the NET API is enabled\n";
			text += "(Workbench options) and read " + CKC_Session.GetDirectory() + "/client.log";
		}
		else
		{
			text = CKC_Session.s_sStatus + "\n\nSession ID: " + CKC_Session.s_sSessionId + "\nYour layer: ";
			if (CKC_Session.s_sHeld.IsEmpty())
				text += "none (everything is read only)";
			else
				text += CKC_Session.s_sHeld;

			text += "\nConnected: ";
			foreach (int i, string member : CKC_Session.s_aMembers)
			{
				if (i > 0)
					text += ", ";

				text += member;
			}

			text += "\n\nLocked layers:";
			foreach (string layer, string user : CKC_Session.s_mLocks)
			{
				text += "\n  " + layer + "  -  " + user;
			}

			if (CKC_Session.s_mLocks.IsEmpty())
				text += " none";
		}

		Workbench.Dialog(CKC_Tools.TITLE, text);
	}
}

//------------------------------------------------------------------------------------------------
class CKC_KeyDialog
{
	[Attribute(desc: "Send this line to the server administrator")]
	string m_sPublicKey;

	[ButtonAttribute("Close", true)]
	protected bool ButtonClose()
	{
		return true;
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "My public key", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF2C2)]
class CKC_KeyPlugin : WorkbenchPlugin
{
	override void Run()
	{
		string key = CKC_Tools.PublicKey();
		if (key.IsEmpty())
		{
			CKC_Tools.StartClient();
			Workbench.Dialog(CKC_Tools.TITLE, "Your key is being created (the first run installs two Python packages).\nOpen this entry again in a minute.");
			return;
		}

		System.ExportToClipboard(key);
		CKC_KeyDialog dialog = new CKC_KeyDialog();
		dialog.m_sPublicKey = key;
		Workbench.ScriptDialog(CKC_Tools.TITLE, "Your public key, copied to the clipboard. The private key stays in %USERPROFILE%\\.ckcollab.", dialog);
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Resync from server", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF021)]
class CKC_ResyncPlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (CKC_Tools.RequireSession())
			CKC_Session.Command("resync");
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Leave the session", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF2F5)]
class CKC_LeavePlugin : WorkbenchPlugin
{
	override void Run()
	{
		if (CKC_Tools.RequireSession())
			CKC_Session.Command("leave");
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Local server - start", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF233)]
class CKC_ServerPlugin : WorkbenchPlugin
{
	override void Run()
	{
		string batch = CKC_Tools.FindTool("start-server.bat");
		if (!batch.IsEmpty())
			Workbench.RunCmd("cmd /c start \"CK Collab server\" \"" + batch + "\"", false);
	}
}

//------------------------------------------------------------------------------------------------
class CKC_EnrolDialog
{
	[Attribute(desc: "Your user name on this server (letters, digits, _ . -)")]
	string m_sName;

	[ButtonAttribute("Cancel")]
	protected bool ButtonCancel()
	{
		return false;
	}

	[ButtonAttribute("Authorise", true)]
	protected bool ButtonAuthorise()
	{
		return true;
	}
}

//------------------------------------------------------------------------------------------------
[WorkbenchPluginAttribute(name: "Local server - authorise my key", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF234)]
class CKC_EnrolPlugin : WorkbenchPlugin
{
	override void Run()
	{
		string safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
		string key = CKC_Tools.PublicKey();
		if (!key.StartsWith("ssh-ed25519 ") || !CKC_Tools.OnlyContains(key, safe + "+/= "))
		{
			Workbench.Dialog(CKC_Tools.TITLE, "No key yet: open 'My public key' first.");
			return;
		}

		CKC_EnrolDialog dialog = new CKC_EnrolDialog();
		dialog.m_sName = "admin";
		if (!Workbench.ScriptDialog(CKC_Tools.TITLE, "Authorise this computer's key, as administrator, on the server of this computer.", dialog))
			return;

		if (!CKC_Tools.OnlyContains(dialog.m_sName, safe))
		{
			Workbench.Dialog(CKC_Tools.TITLE, "Invalid user name.");
			return;
		}

		string batch = CKC_Tools.FindTool("start-server.bat");
		if (!batch.IsEmpty())
			Workbench.RunCmd("cmd /c start \"CK Collab\" cmd /k \"\"" + batch + "\" add-user " + dialog.m_sName + " \"" + key + "\" --admin\"", false);
	}
}
#endif // WORKBENCH
