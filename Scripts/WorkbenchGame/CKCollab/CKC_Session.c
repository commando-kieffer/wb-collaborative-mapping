#ifdef WORKBENCH
//! What is known about an object shared with the others
class CKC_Entry
{
	EntityID m_Id;
	int m_iLocal;    // hash of the object as it is here, when last in sync
	int m_iRemote;   // hash of the record the server has
	string m_sLayer;
}

//------------------------------------------------------------------------------------------------
class CKC_Op
{
	bool m_bDelete;
	string m_sId;
	string m_sLayer;
	ref array<string> m_aLines = {};
}

//------------------------------------------------------------------------------------------------
//! in.txt, written by the client before each call
class CKC_Input
{
	bool m_bSeed;
	bool m_bReconcile;
	bool m_bForce;
	bool m_bEnd;
	bool m_bHasHeld;
	string m_sHeld;
	string m_sMe;
	string m_sStatus;
	string m_sSessionId;
	ref array<string> m_aMembers = {};
	ref array<string> m_aLayers = {};
	ref map<string, string> m_mLocks = new map<string, string>();
	ref array<ref CKC_Op> m_aOps = {};

	//------------------------------------------------------------------------------------------------
	bool Load(string path)
	{
		FileHandle file = FileIO.OpenFile(path, FileMode.READ);
		if (!file)
			return false;

		CKC_Op op;
		bool inRecord;
		string line;
		array<string> fields = {};
		while (file.ReadLine(line) >= 0)
		{
			if (inRecord)
			{
				if (line == "END")
					inRecord = false;
				else
					op.m_aLines.Insert(line);

				continue;
			}

			CKC_Record.Fields(line, fields);
			string head = CKC_Record.Field(fields, 0);
			string first = CKC_Record.Field(fields, 1);
			string second = CKC_Record.Field(fields, 2);

			if (head == "PUT")
			{
				op = new CKC_Op();
				op.m_sId = first;
				op.m_sLayer = second;
				m_aOps.Insert(op);
				inRecord = true;
			}
			else if (head == "DEL")
			{
				op = new CKC_Op();
				op.m_bDelete = true;
				op.m_sId = first;
				m_aOps.Insert(op);
			}
			else if (head == "HELD")
			{
				m_bHasHeld = true;
				m_sHeld = first;
			}
			else if (head == "SEED")
				m_bSeed = true;
			else if (head == "RECONCILE")
				m_bReconcile = true;
			else if (head == "FORCE")
				m_bForce = true;
			else if (head == "END_SESSION")
				m_bEnd = true;
			else if (head == "ME")
				m_sMe = first;
			else if (head == "STATUS")
				m_sStatus = first;
			else if (head == "SESSION")
				m_sSessionId = first;
			else if (head == "MEMBER")
				m_aMembers.Insert(first);
			else if (head == "LAYER")
				m_aLayers.Insert(first);
			else if (head == "LOCK")
				m_mLocks.Set(first, second);
		}

		file.Close();
		return true;
	}
}

//------------------------------------------------------------------------------------------------
//! Editor side of a shared mapping session. The client process calls it about once a second.
class CKC_Session
{
	static const string DIRECTORY = "$profile:CKCollab";
	static const int MAX_RECORDS_PER_CALL = 500;
	static const int ROUND_ROBIN_PER_CALL = 100;
	static const int SELECTION_PER_CALL = 200;
	static const int SELECTION_MILLISECONDS = 40;
	static const int ROUND_ROBIN_MILLISECONDS = 15;

	static string s_sMe;
	static string s_sStatus;
	static string s_sSessionId; // what others type to join
	static string s_sHeld;
	static ref array<string> s_aMembers = {};
	static ref map<string, string> s_mLocks = new map<string, string>();
	static int s_iLastExchange;

	protected static string s_sInstance;
	protected static string s_sWorld;
	protected static ref array<string> s_aCommands = {};
	protected static ref map<string, ref CKC_Entry> s_mEntries = new map<string, ref CKC_Entry>();
	protected static ref map<EntityID, string> s_mIds = new map<EntityID, string>();
	protected static ref array<EntityID> s_aPreviousSelection = {};
	protected static ref map<string, bool> s_mOurLocks = new map<string, bool>();
	protected static int s_iCursor;
	protected static int s_iSelectionCursor;
	protected static int s_iTick;
	protected static int s_iLastCount;
	protected static bool s_bMembershipPending;
	protected static string s_sActive; // the editor's active layer when we last looked
	protected static int s_iSubScene = -1; // the sub-scene the session works on
	protected static bool s_bElsewhere;

	//------------------------------------------------------------------------------------------------
	// Used by the menu entries
	//------------------------------------------------------------------------------------------------
	static void Command(string command)
	{
		s_aCommands.Insert(command);
	}

	//------------------------------------------------------------------------------------------------
	//! True while the client process is talking to us
	static bool IsConnected()
	{
		return s_iLastExchange != 0 && System.GetTickCount() - s_iLastExchange < 15000;
	}

	//------------------------------------------------------------------------------------------------
	static string GetDirectory()
	{
		FileIO.MakeDirectory(DIRECTORY);
		string absolute;
		Workbench.GetAbsolutePath(DIRECTORY, absolute, false);
		return absolute;
	}

	//------------------------------------------------------------------------------------------------
	static WorldEditorAPI GetApi()
	{
		WorldEditor worldEditor = Workbench.GetModule(WorldEditor);
		if (!worldEditor || worldEditor.IsPrefabEditMode())
			return null;

		return worldEditor.GetApi();
	}

	//------------------------------------------------------------------------------------------------
	//! Layer paths of the current sub-scene
	static void Layers(notnull WorldEditorAPI api, notnull array<string> layers)
	{
		int subScene = api.GetCurrentSubScene();
		array<string> items = {};
		api.GetSubsceneFolders(subScene, items);
		if (!items.Contains("default"))
			items.InsertAt("default", 0);

		foreach (string item : items)
		{
			if (item == "default" || api.GetSubsceneLayerPath(subScene, api.GetSubsceneLayerId(subScene, item)) == item)
				layers.Insert(item);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! \return id of the layer, created (with its parents) if missing
	static int EnsureLayer(notnull WorldEditorAPI api, string path)
	{
		int subScene = api.GetCurrentSubScene();
		array<string> existing = {};
		api.GetSubsceneFolders(subScene, existing);

		array<string> parts = {};
		path.Split("/", parts, true);
		string current;
		foreach (string part : parts)
		{
			string next = part;
			if (!current.IsEmpty())
				next = current + "/" + part;

			if (next != "default" && !existing.Contains(next))
				api.CreateSubsceneLayer(subScene, part, current);

			current = next;
		}

		return api.GetSubsceneLayerId(subScene, path);
	}

	//------------------------------------------------------------------------------------------------
	static bool Covers(string locked, string layer)
	{
		if (locked.IsEmpty())
			return false;

		return layer == locked || layer.StartsWith(locked + "/");
	}

	//------------------------------------------------------------------------------------------------
	// Exchange with the client
	//------------------------------------------------------------------------------------------------
	static bool Exchange(out string message)
	{
		FileIO.MakeDirectory(DIRECTORY);
		CKC_Input request = new CKC_Input();
		if (!request.Load(DIRECTORY + "/in.txt"))
		{
			message = "cannot read in.txt";
			return false;
		}

		FileHandle output = FileIO.OpenFile(DIRECTORY + "/out.txt", FileMode.WRITE);
		if (!output)
		{
			message = "cannot write out.txt";
			return false;
		}

		Run(request, output);
		output.Close();
		return true;
	}

	//------------------------------------------------------------------------------------------------
	protected static void Run(CKC_Input request, FileHandle output)
	{
		s_sMe = request.m_sMe;
		s_sStatus = request.m_sStatus;
		if (!request.m_sSessionId.IsEmpty() && request.m_sSessionId != s_sSessionId)
			Print("CK Collab: session ID " + request.m_sSessionId + " - give it to the people who should join");

		s_sSessionId = request.m_sSessionId;
		s_aMembers = request.m_aMembers;
		s_mLocks = request.m_mLocks;
		s_iLastExchange = System.GetTickCount();
		if (s_sInstance.IsEmpty())
			s_sInstance = NewId();

		WorldEditorAPI api = GetApi();
		string world;
		if (api)
			world = SCR_WorldEditorToolHelper.GetWorldPath();

		if (!world.IsEmpty() && world != s_sWorld)
		{
			if (!s_sWorld.IsEmpty())
				Invalidate();

			s_sWorld = world;
		}

		output.WriteLine("INSTANCE\t" + s_sInstance);
		if (!world.IsEmpty())
			output.WriteLine("WORLD\t" + world);

		//--- A layer of another sub-scene (the parent world) was made active: touch nothing
		bool elsewhere = api && s_iSubScene >= 0 && !request.m_bEnd && api.GetCurrentSubScene() != s_iSubScene;
		if (elsewhere && !s_bElsewhere)
			Print("CK Collab: paused. Make a layer of your own sub-scene active again.", LogLevel.WARNING);

		s_bElsewhere = elsewhere;

		bool normal = request.m_bHasHeld && !request.m_bSeed && !request.m_bReconcile && !request.m_bEnd;
		if (api && !world.IsEmpty() && !elsewhere && normal)
			FollowActiveLayer(api);

		foreach (string command : s_aCommands)
		{
			output.WriteLine("CMD\t" + command);
		}

		s_aCommands.Clear();

		//--- No editable world (none open, or play mode): report only
		if (!api || world.IsEmpty() || elsewhere)
			return;

		if (request.m_bEnd)
		{
			RestoreLocks(api);
			Forget();
			s_sHeld = string.Empty;
			s_sActive = string.Empty;
			return;
		}
		else if (request.m_bSeed)
		{
			Seed(api, output);
		}
		else if (request.m_bReconcile)
		{
			Reconcile(api, request, output);
		}
		else if (request.m_bHasHeld)
		{
			Step(api, request, output);
		}

		//--- Whatever we changed ourselves is not a choice of the user
		s_sActive = ActiveLayer(api);
	}

	//------------------------------------------------------------------------------------------------
	//! The layer new objects go into
	static string ActiveLayer(notnull WorldEditorAPI api)
	{
		string layer = api.GetActiveSubsceneLayer(api.GetCurrentSubScene());
		if (layer.IsEmpty())
			return "default";

		return layer;
	}

	//------------------------------------------------------------------------------------------------
	//! \return who else holds this layer, one above it or one below it, empty if nobody does
	static string OtherHolder(string layer)
	{
		foreach (string locked, string user : s_mLocks)
		{
			if (user != s_sMe && (Covers(locked, layer) || Covers(layer, locked)))
				return user;
		}

		return string.Empty;
	}

	//------------------------------------------------------------------------------------------------
	//! Making a layer active asks for its lock
	protected static void FollowActiveLayer(notnull WorldEditorAPI api)
	{
		string previous = s_sActive;
		string active = ActiveLayer(api);
		//--- At first nothing was chosen yet; layers under the held one are ours already
		if (previous.IsEmpty() || active == previous || Covers(s_sHeld, active))
			return;

		string holder = OtherHolder(active);
		if (holder.IsEmpty())
		{
			Command("lock\t" + active);
			return;
		}

		Print("CK Collab: '" + active + "' is locked by " + holder, LogLevel.WARNING);
		if (!s_sHeld.IsEmpty())
			previous = s_sHeld;

		api.SetActiveSubsceneLayer(api.GetCurrentSubScene(), previous);
	}

	//------------------------------------------------------------------------------------------------
	//! The editor content can no longer be matched with what we knew: the client will resync
	protected static void Invalidate()
	{
		Forget();
		s_sHeld = string.Empty;
		s_mOurLocks.Clear();
		s_sActive = string.Empty;
		s_sInstance = NewId();
	}

	//------------------------------------------------------------------------------------------------
	protected static void Forget()
	{
		s_mEntries.Clear();
		s_mIds.Clear();
		s_aPreviousSelection.Clear();
		s_iCursor = 0;
		s_iSelectionCursor = 0;
		s_bMembershipPending = true;
		s_iSubScene = -1;
	}

	//------------------------------------------------------------------------------------------------
	protected static string NewId()
	{
		return Workbench.GenerateGloballyUniqueID64();
	}

	//------------------------------------------------------------------------------------------------
	protected static CKC_Entry Remember(string id, IEntitySource source, string layer, int localHash, int remoteHash)
	{
		CKC_Entry entry = new CKC_Entry();
		entry.m_Id = source.GetID();
		entry.m_sLayer = layer;
		entry.m_iLocal = localHash;
		entry.m_iRemote = remoteHash;
		s_mEntries.Set(id, entry);
		s_mIds.Set(entry.m_Id, id);
		return entry;
	}

	//------------------------------------------------------------------------------------------------
	protected static void Drop(string id)
	{
		CKC_Entry entry;
		if (!s_mEntries.Find(id, entry))
			return;

		s_mIds.Remove(entry.m_Id);
		s_mEntries.Remove(id);
	}

	//------------------------------------------------------------------------------------------------
	//! The terrain and the world itself have data of their own: never sent, replaced or deleted
	static bool IsShared(IEntitySource source)
	{
		if (!source || source.GetParent())
			return false;

		string className = source.GetClassName();
		return !className.EndsWith("TerrainEntity") && !className.EndsWith("WorldEntity");
	}

	//------------------------------------------------------------------------------------------------
	protected static void CollectTopLevel(WorldEditorAPI api, notnull map<EntityID, IEntitySource> entities)
	{
		int subScene = api.GetCurrentSubScene();
		for (int i = 0, count = api.GetEntityCount(subScene); i < count; i++)
		{
			IEntitySource source = api.GetEntity(subScene, i);
			if (IsShared(source))
				entities.Set(source.GetID(), source);
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void WritePut(FileHandle output, string id, string layer, array<string> lines)
	{
		output.WriteLine("PUT\t" + id + "\t" + layer);
		foreach (string line : lines)
		{
			output.WriteLine(line);
		}

		output.WriteLine("END");
	}

	//------------------------------------------------------------------------------------------------
	//! Sends the object if it changed since the last sync
	protected static void Check(WorldEditorAPI api, IEntitySource source, FileHandle output, inout int budget)
	{
		string layer = api.GetEntitySubsceneLayer(api.GetCurrentSubScene(), source);
		string id;
		CKC_Entry entry;
		if (s_mIds.Find(source.GetID(), id))
			s_mEntries.Find(id, entry);

		if (!entry)
		{
			if (!Covers(s_sHeld, layer))
				return;
		}
		else if (!Covers(s_sHeld, layer) && !Covers(s_sHeld, entry.m_sLayer))
		{
			return;
		}

		array<string> lines = {};
		CKC_Record.Serialize(source, lines);
		int hash = CKC_Record.Hash(layer, lines);
		if (entry && entry.m_iLocal == hash)
			return;

		if (!entry)
		{
			id = NewId();
			entry = Remember(id, source, layer, hash, hash);
		}

		entry.m_iLocal = hash;
		entry.m_iRemote = hash;
		entry.m_sLayer = layer;
		WritePut(output, id, layer, lines);
		budget--;
	}

	//------------------------------------------------------------------------------------------------
	protected static IEntitySource TopLevelOf(IEntitySource source)
	{
		while (source && source.GetParent())
		{
			source = source.GetParent().ToEntitySource();
		}

		return source;
	}

	//------------------------------------------------------------------------------------------------
	//! Looks for local changes in the held layer.
	//! \param full every object of the layer (before releasing it), else what is likely to have changed
	//! \return false if there is more to send than one call allows
	protected static bool Scan(WorldEditorAPI api, FileHandle output, inout int budget, bool full)
	{
		if (s_sHeld.IsEmpty())
			return true;

		int subScene = api.GetCurrentSubScene();
		int count = api.GetEntityCount(subScene);
		s_iTick++;
		bool membership = full || s_bMembershipPending || count != s_iLastCount || s_iTick % 10 == 0;
		s_iLastCount = count;

		if (membership)
		{
			s_bMembershipPending = false;
			map<EntityID, IEntitySource> alive = new map<EntityID, IEntitySource>();
			CollectTopLevel(api, alive);

			array<string> gone = {};
			int knownElsewhere;
			int lostElsewhere;
			foreach (string id, CKC_Entry entry : s_mEntries)
			{
				bool inHeld = Covers(s_sHeld, entry.m_sLayer);
				if (!inHeld)
					knownElsewhere++;

				if (alive.Contains(entry.m_Id))
					continue;

				if (inHeld)
					gone.Insert(id);
				else
					lostElsewhere++;
			}

			//--- Locked layers cannot lose objects: the world was reloaded behind our back
			if (lostElsewhere > 10 && lostElsewhere * 2 > knownElsewhere)
			{
				Invalidate();
				return true;
			}

			foreach (string deleted : gone)
			{
				output.WriteLine("DEL\t" + deleted);
				Drop(deleted);
			}

			for (int i = 0, total = alive.Count(); i < total; i++)
			{
				IEntitySource source = alive.GetElement(i);
				if (!full && s_mIds.Contains(source.GetID()))
					continue;

				if (budget <= 0)
				{
					s_bMembershipPending = true;
					return false;
				}

				Check(api, source, output, budget);
			}
		}

		if (full)
			return true;

		//--- What is selected, and what was selected a moment ago
		array<EntityID> selection = {};
		int selected = api.GetSelectedEntitiesCount();
		int until = System.GetTickCount() + SELECTION_MILLISECONDS;
		for (int s = 0, amount = Math.Min(selected, SELECTION_PER_CALL); s < amount && budget > 0 && System.GetTickCount() <= until; s++)
		{
			if (s_iSelectionCursor >= selected)
				s_iSelectionCursor = 0;

			IEntitySource picked = TopLevelOf(api.GetSelectedEntity(s_iSelectionCursor));
			s_iSelectionCursor++;
			if (!IsShared(picked) || picked.GetSubScene() != subScene)
				continue;

			selection.Insert(picked.GetID());
			Check(api, picked, output, budget);
		}

		foreach (EntityID previous : s_aPreviousSelection)
		{
			if (budget <= 0 || selection.Contains(previous))
				continue;

			IEntitySource left = api.FindEntityByID(previous);
			if (IsShared(left))
				Check(api, left, output, budget);
		}

		s_aPreviousSelection = selection;

		//--- Everything else, a few objects at a time (tools and scripts change unselected objects)
		until = System.GetTickCount() + ROUND_ROBIN_MILLISECONDS;
		for (int step = 0; step < ROUND_ROBIN_PER_CALL && step < count && budget > 0 && System.GetTickCount() <= until; step++)
		{
			s_iCursor++;
			if (s_iCursor >= count)
				s_iCursor = 0;

			IEntitySource next = api.GetEntity(subScene, s_iCursor);
			if (IsShared(next))
				Check(api, next, output, budget);
		}

		return budget > 0;
	}

	//------------------------------------------------------------------------------------------------
	//! Normal call: send our changes, apply theirs, follow the lock
	protected static void Step(WorldEditorAPI api, CKC_Input request, FileHandle output)
	{
		foreach (string layer : request.m_aLayers)
		{
			EnsureLayer(api, layer);
		}

		string target = request.m_sHeld;
		bool switching = target != s_sHeld;
		int budget = MAX_RECORDS_PER_CALL;

		//--- Everything done in the layer we are leaving goes first
		if (switching && !s_sHeld.IsEmpty() && !Scan(api, output, budget, true))
		{
			output.WriteLine("MORE");
			return;
		}

		if (!request.m_aOps.IsEmpty())
			Apply(api, request.m_aOps);

		if (switching)
		{
			s_sHeld = target;
			s_bMembershipPending = true;
			if (!target.IsEmpty())
			{
				Rebaseline(api);
				if (!Covers(target, ActiveLayer(api)))
					api.SetActiveSubsceneLayer(api.GetCurrentSubScene(), target);
			}
		}

		EnforceLocks(api);
		if (!Scan(api, output, budget, false))
			output.WriteLine("MORE");

		output.WriteLine("APPLIED");
	}

	//------------------------------------------------------------------------------------------------
	//! Newly locked layer: what it holds now is the starting point, nothing to send
	protected static void Rebaseline(WorldEditorAPI api)
	{
		int subScene = api.GetCurrentSubScene();
		map<EntityID, IEntitySource> alive = new map<EntityID, IEntitySource>();
		CollectTopLevel(api, alive);
		foreach (string id, CKC_Entry entry : s_mEntries)
		{
			if (!Covers(s_sHeld, entry.m_sLayer))
				continue;

			IEntitySource source = alive.Get(entry.m_Id);
			if (!source)
				continue;

			array<string> lines = {};
			CKC_Record.Serialize(source, lines);
			entry.m_iLocal = CKC_Record.Hash(api.GetEntitySubsceneLayer(subScene, source), lines);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Makes an existing object match the received one, in place when only its transform changed
	protected static IEntitySource Update(WorldEditorAPI api, IEntitySource source, CKC_Op op)
	{
		if (api.GetEntitySubsceneLayer(api.GetCurrentSubScene(), source) == op.m_sLayer)
		{
			array<string> current = {};
			CKC_Record.Serialize(source, current);

			array<string> oldRest = {};
			array<string> newRest = {};
			map<string, string> oldTransform = new map<string, string>();
			map<string, string> newTransform = new map<string, string>();
			CKC_Record.SplitTransform(current, oldRest, oldTransform);
			CKC_Record.SplitTransform(op.m_aLines, newRest, newTransform);

			if (CKC_Record.Same(oldRest, newRest))
			{
				foreach (string name, string value : newTransform)
				{
					if (oldTransform.Get(name) != value)
						api.SetVariableValue(source, null, name, value);
				}

				for (int i = 0, count = oldTransform.Count(); i < count; i++)
				{
					if (!newTransform.Contains(oldTransform.GetKey(i)))
						api.ClearVariableValue(source, null, oldTransform.GetKey(i));
				}

				return source;
			}
		}

		api.DeleteEntity(source);
		return CKC_Record.Create(api, EnsureLayer(api, op.m_sLayer), op.m_aLines);
	}

	//------------------------------------------------------------------------------------------------
	protected static void StoreApplied(WorldEditorAPI api, string id, IEntitySource source, int remoteHash)
	{
		string layer = api.GetEntitySubsceneLayer(api.GetCurrentSubScene(), source);
		array<string> lines = {};
		CKC_Record.Serialize(source, lines);
		Remember(id, source, layer, CKC_Record.Hash(layer, lines), remoteHash);
	}

	//------------------------------------------------------------------------------------------------
	protected static void Apply(WorldEditorAPI api, array<ref CKC_Op> ops)
	{
		map<EntityID, IEntitySource> alive = new map<EntityID, IEntitySource>();
		CollectTopLevel(api, alive);
		UnlockOurs(api);
		api.BeginEntityAction("CK Collab: remote changes");

		foreach (CKC_Op op : ops)
		{
			CKC_Entry entry;
			IEntitySource source = null;
			if (s_mEntries.Find(op.m_sId, entry))
				source = alive.Get(entry.m_Id);

			if (op.m_bDelete)
			{
				if (source)
					api.DeleteEntity(source);

				Drop(op.m_sId);
				continue;
			}

			int remoteHash = CKC_Record.Hash(op.m_sLayer, op.m_aLines);
			if (source && entry.m_iRemote == remoteHash)
				continue;

			if (source)
				source = Update(api, source, op);
			else
				source = CKC_Record.Create(api, EnsureLayer(api, op.m_sLayer), op.m_aLines);

			Drop(op.m_sId);
			if (source)
				StoreApplied(api, op.m_sId, source, remoteHash);
			else
				Print("CK Collab: could not create an object received from the server: " + op.m_aLines[0], LogLevel.WARNING);
		}

		api.EndEntityAction("CK Collab: remote changes");
		api.UpdateSelectionGui();
	}

	//------------------------------------------------------------------------------------------------
	//! First upload: the world of the project owner
	protected static void Seed(WorldEditorAPI api, FileHandle output)
	{
		Forget();
		s_sHeld = string.Empty;
		s_iSubScene = api.GetCurrentSubScene();

		array<string> layers = {};
		Layers(api, layers);
		foreach (string name : layers)
		{
			output.WriteLine("LAYER\t" + name);
		}

		int subScene = api.GetCurrentSubScene();
		for (int i = 0, count = api.GetEntityCount(subScene); i < count; i++)
		{
			IEntitySource source = api.GetEntity(subScene, i);
			if (!IsShared(source))
				continue;

			string layer = api.GetEntitySubsceneLayer(subScene, source);
			array<string> lines = {};
			CKC_Record.Serialize(source, lines);
			int hash = CKC_Record.Hash(layer, lines);
			string id = NewId();
			Remember(id, source, layer, hash, hash);
			WritePut(output, id, layer, lines);
		}

		output.WriteLine("APPLIED");
	}

	//------------------------------------------------------------------------------------------------
	//! Key that survives small serialization differences: layer, class, prefab, name and position
	protected static string LooseKey(string layer, array<string> lines)
	{
		string key = layer + "|" + lines[0];
		foreach (string line : lines)
		{
			if (line.StartsWith("v\tcoords\t"))
				return key + "|" + line;
		}

		return key;
	}

	//------------------------------------------------------------------------------------------------
	//! Join or resync: the server copy wins. Objects we already have are kept.
	protected static void Reconcile(WorldEditorAPI api, CKC_Input request, FileHandle output)
	{
		s_sHeld = string.Empty;
		foreach (string layerName : request.m_aLayers)
		{
			EnsureLayer(api, layerName);
		}

		int subScene = api.GetCurrentSubScene();
		array<IEntitySource> locals = {};
		array<string> exactKeys = {};
		array<string> looseKeys = {};
		map<string, ref array<int>> exact = new map<string, ref array<int>>();
		map<string, ref array<int>> loose = new map<string, ref array<int>>();

		for (int i = 0, count = api.GetEntityCount(subScene); i < count; i++)
		{
			IEntitySource source = api.GetEntity(subScene, i);
			if (!IsShared(source))
				continue;

			string layer = api.GetEntitySubsceneLayer(subScene, source);
			array<string> lines = {};
			CKC_Record.Serialize(source, lines);
			int index = locals.Insert(source);
			AddKey(exact, layer + "|" + CKC_Record.Hash(layer, lines).ToString(), index);
			AddKey(loose, LooseKey(layer, lines), index);
		}

		array<bool> used = {};
		used.Resize(locals.Count());
		array<int> sameAs = {};
		array<int> closeTo = {};

		foreach (CKC_Op op : request.m_aOps)
		{
			int found = -1;
			if (!op.m_bDelete)
				found = Take(exact, op.m_sLayer + "|" + CKC_Record.Hash(op.m_sLayer, op.m_aLines).ToString(), used);

			sameAs.Insert(found);
		}

		int missing;
		foreach (int o, CKC_Op looseOp : request.m_aOps)
		{
			int close = -1;
			if (!looseOp.m_bDelete && sameAs[o] < 0)
			{
				close = Take(loose, LooseKey(looseOp.m_sLayer, looseOp.m_aLines), used);
				if (close < 0)
					missing++;
			}

			closeTo.Insert(close);
		}

		int extras;
		foreach (bool taken : used)
		{
			if (!taken)
				extras++;
		}

		int limit = locals.Count() * 3 / 10;
		if (limit < 20)
			limit = 20;

		if (extras > limit && !request.m_bForce)
		{
			output.WriteLine("BLOCKED\t" + extras.ToString() + "\t" + missing.ToString());
			return;
		}

		UnlockOurs(api);
		api.BeginEntityAction("CK Collab: resync");
		for (int e = 0, total = locals.Count(); e < total; e++)
		{
			if (!used[e])
				api.DeleteEntity(locals[e]);
		}

		Forget();
		s_iSubScene = subScene;
		foreach (int n, CKC_Op applied : request.m_aOps)
		{
			if (applied.m_bDelete)
				continue;

			int remoteHash = CKC_Record.Hash(applied.m_sLayer, applied.m_aLines);
			IEntitySource result;
			if (sameAs[n] >= 0)
				result = locals[sameAs[n]];
			else if (closeTo[n] >= 0)
				result = Update(api, locals[closeTo[n]], applied);
			else
				result = CKC_Record.Create(api, EnsureLayer(api, applied.m_sLayer), applied.m_aLines);

			if (result)
				StoreApplied(api, applied.m_sId, result, remoteHash);
			else
				Print("CK Collab: could not create an object received from the server: " + applied.m_aLines[0], LogLevel.WARNING);
		}

		api.EndEntityAction("CK Collab: resync");
		api.UpdateSelectionGui();

		if (request.m_bHasHeld)
			s_sHeld = request.m_sHeld;

		EnforceLocks(api);
		output.WriteLine("APPLIED");
	}

	//------------------------------------------------------------------------------------------------
	protected static void AddKey(map<string, ref array<int>> keys, string key, int index)
	{
		array<int> list = keys.Get(key);
		if (!list)
		{
			list = {};
			keys.Set(key, list);
		}

		list.Insert(index);
	}

	//------------------------------------------------------------------------------------------------
	protected static int Take(map<string, ref array<int>> keys, string key, array<bool> used)
	{
		array<int> list = keys.Get(key);
		if (!list)
			return -1;

		foreach (int index : list)
		{
			if (!used[index])
			{
				used[index] = true;
				return index;
			}
		}

		return -1;
	}

	//------------------------------------------------------------------------------------------------
	// Editor layer locks: only the layer we hold stays editable
	//------------------------------------------------------------------------------------------------
	protected static void EnforceLocks(WorldEditorAPI api)
	{
		int subScene = api.GetCurrentSubScene();
		array<string> layers = {};
		Layers(api, layers);
		foreach (string layer : layers)
		{
			int layerId = api.GetSubsceneLayerId(subScene, layer);
			//--- A locked layer also locks what is under it, so the parents of the held layer
			//--- stay unlocked (the server still refuses changes made in them)
			bool editable = Covers(s_sHeld, layer) || Covers(layer, s_sHeld);
			bool locked = api.IsEntityLayerLocked(subScene, layerId);
			if (editable && locked)
			{
				api.UnlockEntityLayer(subScene, layerId);
				s_mOurLocks.Remove(layer);
			}
			else if (!editable && !locked)
			{
				api.LockEntityLayer(subScene, layerId);
				s_mOurLocks.Set(layer, true);
			}
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void UnlockOurs(WorldEditorAPI api)
	{
		int subScene = api.GetCurrentSubScene();
		if (s_iSubScene >= 0)
			subScene = s_iSubScene;

		for (int i = 0, count = s_mOurLocks.Count(); i < count; i++)
		{
			api.UnlockEntityLayer(subScene, api.GetSubsceneLayerId(subScene, s_mOurLocks.GetKey(i)));
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void RestoreLocks(WorldEditorAPI api)
	{
		UnlockOurs(api);
		s_mOurLocks.Clear();
	}
}
#endif // WORKBENCH
