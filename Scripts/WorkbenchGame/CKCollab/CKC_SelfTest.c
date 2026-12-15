#ifdef WORKBENCH
//! Checks on this Workbench what the synchronisation relies on. Creates a few objects in a
//! temporary layer of the open world, copies them from their records, then removes everything.
//! Results: console.log, lines starting with CKCTEST.
[WorkbenchPluginAttribute(name: "Self test", category: "CK Collab", wbModules: { "WorldEditor" }, awesomeFontCode: 0xF0C3)]
class CKC_SelfTestPlugin : WorkbenchPlugin
{
	static const string LAYER = "CKC_SelfTest";

	protected int m_iFailures;

	//------------------------------------------------------------------------------------------------
	protected void Expect(bool condition, string what)
	{
		if (condition)
		{
			Print("CKCTEST ok   " + what);
		}
		else
		{
			Print("CKCTEST FAIL " + what);
			m_iFailures++;
		}
	}

	//------------------------------------------------------------------------------------------------
	protected void Dump(string title, array<string> lines)
	{
		Print("CKCTEST --- " + title);
		foreach (int i, string line : lines)
		{
			if (i >= 40)
				break;

			Print("CKCTEST     " + line);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Delete then recreate from the record, as another computer would
	protected IEntitySource RoundTrip(WorldEditorAPI api, IEntitySource source, int layerId, string label)
	{
		if (!source)
		{
			Expect(false, label + ": could not be created");
			return null;
		}

		array<string> before = {};
		CKC_Record.Serialize(source, before);
		Dump(label, before);

		api.DeleteEntity(source);
		IEntitySource copy = CKC_Record.Create(api, layerId, before);
		if (!copy)
		{
			Expect(false, label + ": could not be recreated");
			return null;
		}

		array<string> after = {};
		CKC_Record.Serialize(copy, after);
		bool same = CKC_Record.Same(before, after);
		Expect(same, label + ": copy identical to the original");
		if (!same)
			Dump(label + " (copy)", after);

		return copy;
	}

	//------------------------------------------------------------------------------------------------
	protected void Lists(WorldEditorAPI api, IEntitySource source)
	{
		for (int c = 0, count = source.GetComponentCount(); c < count; c++)
		{
			IEntityComponentSource component = source.GetComponent(c);
			for (int v = 0, total = component.GetNumVars(); v < total; v++)
			{
				DataVarType type = component.GetDataVarType(v);
				string sample;
				if (type == DataVarType.STRING_ARRAY)
					sample = "alpha\tbeta";
				else if (type == DataVarType.INTEGER_ARRAY)
					sample = "3\t7";
				else if (type == DataVarType.SCALAR_ARRAY)
					sample = "1.500000\t2.250000";
				else
					continue;

				string name = component.GetVarName(v);
				array<string> fields = {};
				CKC_Record.Fields("l\t" + name + "\t" + sample, fields);
				CKC_Record.ApplyList(api, component, null, fields);

				array<string> now = {};
				CKC_Record.ReadList(component, name, type, now);
				Expect(now.Count() == 2, "list " + component.GetClassName() + "." + name + " has " + now.Count().ToString() + " items");
				return;
			}
		}

		Print("CKCTEST note no list property found to test on " + source.GetClassName());
	}

	//------------------------------------------------------------------------------------------------
	//! Adds a few vanilla buildings that come with child objects (doors, windows, furniture)
	protected void FindBuildings(WorldEditorAPI api, int layerId, notnull array<ResourceName> prefabs)
	{
		array<ResourceName> found = {};
		SearchResourcesFilter filter = new SearchResourcesFilter();
		filter.fileExtensions = { "et" };
		filter.rootPath = "$ArmaReforger:Prefabs/Structures";
		filter.searchStr = { "House" };
		ResourceDatabase.SearchResources(filter, found.Insert);
		Print("CKCTEST note " + found.Count().ToString() + " house prefabs found");

		int wanted = 3;
		for (int i = 0, count = Math.Min(found.Count(), 60); i < count && wanted > 0; i++)
		{
			IEntitySource source = api.CreateEntity(found[i], string.Empty, layerId, null, "60 1 60", vector.Zero);
			if (!source)
				continue;

			if (source.GetNumChildren() > 2)
			{
				prefabs.Insert(found[i]);
				wanted--;
			}

			api.DeleteEntity(source);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Vanilla prefabs with children and configured components: record size and faithful copies
	protected void RealPrefabs(WorldEditorAPI api, int layerId)
	{
		array<ResourceName> prefabs = {
			"{1200EAC7C79003AF}Prefabs/Rocks/Granite/GraniteRock_03_V2.et",
			"{FD1CE2903D41D4A7}Prefabs/Structures/Walls/Concrete/ConcreteRetainingWall_01/ConcreteRetainingWall_01_8m.et"
		};
		FindBuildings(api, layerId, prefabs);

		foreach (ResourceName prefab : prefabs)
		{
			string label = FilePath.StripPath(prefab);
			IEntitySource source = api.CreateEntity(prefab, string.Empty, layerId, null, "50 1 50", "0 30 0");
			if (!source)
			{
				Print("CKCTEST note not available: " + label);
				continue;
			}

			int start = System.GetTickCount();
			array<string> lines = {};
			for (int n = 0; n < 100; n++)
			{
				lines.Clear();
				CKC_Record.Serialize(source, lines);
			}

			int length;
			foreach (string line : lines)
			{
				length += line.Length() + 1;
			}

			Print("CKCTEST note " + label + ": " + source.GetNumChildren().ToString() + " children, " + source.GetComponentCount().ToString()
				+ " components, record " + length.ToString() + " bytes, 100 reads in " + (System.GetTickCount() - start).ToString() + " ms");
			Expect(length < 600, label + ": an untouched instance has a small record");

			//--- Change something on the instance, and on one of its children
			api.SetVariableValue(source, null, "scale", "1.5");
			bool childEdited;
			if (source.GetNumChildren() > 0)
				childEdited = api.SetVariableValue(source.GetChild(0).ToEntitySource(), null, "coords", "1 2 3");

			IEntitySource copy = RoundTrip(api, source, layerId, label);
			if (childEdited && copy)
			{
				vector position;
				copy.GetChild(0).Get("coords", position);
				Expect(position == "1 2 3", label + ": the edit of a child is carried over");
			}

			if (copy)
				api.DeleteEntity(copy);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! One request as the client would send it. \return the commands the plugin answered with
	protected string Ask(array<string> lines)
	{
		CKC_Tools.WriteFile("in.txt", lines);
		string message;
		if (!CKC_Session.Exchange(message))
			return "error " + message;

		array<string> output = {};
		CKC_Tools.ReadFile("out.txt", output);
		string commands;
		foreach (string line : output)
		{
			if (line.StartsWith("CMD\t"))
				commands += line.Substring(4, line.Length() - 4) + ";";
		}

		return commands;
	}

	//------------------------------------------------------------------------------------------------
	//! Making a layer active asks for its lock, also while the editor has it locked
	protected void ActiveLayerChecks(WorldEditorAPI api)
	{
		int subScene = api.GetCurrentSubScene();
		string mine = LAYER + "/Nested";
		CKC_Session.EnsureLayer(api, mine);
		int mineId = api.GetSubsceneLayerId(subScene, mine);
		int parentId = api.GetSubsceneLayerId(subScene, LAYER);

		api.LockEntityLayer(subScene, parentId);
		Print("CKCTEST note a locked parent locks its child: " + api.IsEntityLayerLockedHierarchy(subScene, mineId).ToString());
		api.UnlockEntityLayer(subScene, parentId);

		api.SetActiveSubsceneLayer(subScene, "default");
		Print("CKCTEST note sub-scene " + subScene.ToString() + ", the default layer reads as '" + api.GetActiveSubsceneLayer(subScene) + "'");

		array<string> seed = { "ME\tme", "SEED" };
		array<string> idle = { "ME\tme", "HELD\t" };
		Ask(seed);
		Ask(idle);
		Expect(api.IsEntityLayerLocked(subScene, mineId), "with nothing held, layers are locked");

		api.SetActiveSubsceneLayer(subScene, mine);
		Expect(CKC_Session.ActiveLayer(api) == mine, "a locked layer can be made active");
		Expect(Ask(idle) == "lock\t" + mine + ";", "making a layer active asks for its lock");
		Expect(Ask(idle).IsEmpty(), "and asks only once");

		array<string> granted = { "ME\tme", "HELD\t" + mine, "LOCK\t" + mine + "\tme" };
		Ask(granted);
		Expect(!api.IsEntityLayerLockedHierarchy(subScene, mineId), "the held sub-layer is editable");
		Expect(Ask(idle).IsEmpty(), "releasing does not ask again");

		api.SetActiveSubsceneLayer(subScene, "default");
		Ask(idle);
		array<string> taken = { "ME\tme", "HELD\t", "LOCK\t" + mine + "\tbob" };
		api.SetActiveSubsceneLayer(subScene, mine);
		Expect(Ask(taken).IsEmpty(), "no request for a layer someone else holds");
		Expect(CKC_Session.ActiveLayer(api) == "default", "and the active layer goes back");

		//--- A layer of the parent world, when this world is a sub-scene
		if (subScene > 0)
		{
			api.SetActiveSubsceneLayer(0, "default");
			int current = api.GetCurrentSubScene();
			Print("CKCTEST note after activating a layer of sub-scene 0, the current sub-scene is " + current.ToString());
			if (current != subScene)
				Expect(Ask(idle).IsEmpty(), "paused while another sub-scene is current");

			api.SetActiveSubsceneLayer(subScene, "default");
			Expect(api.GetCurrentSubScene() == subScene, "back on the sub-scene of the world");
		}

		array<string> end = { "END_SESSION" };
		Ask(end);
		Expect(!api.IsEntityLayerLocked(subScene, mineId), "leaving unlocks the layers");
		api.DeleteSubsceneFolder(subScene, mine);
		api.DeleteSubsceneFolder(subScene, LAYER);
	}

	//------------------------------------------------------------------------------------------------
	override void Run()
	{
		WorldEditorAPI api = CKC_Session.GetApi();
		if (!api || !SCR_WorldEditorToolHelper.IsWorldLoaded())
		{
			Print("CKCTEST FAIL no world open");
			return;
		}

		if (CKC_Session.IsConnected())
		{
			Print("CKCTEST FAIL leave the session first");
			return;
		}

		m_iFailures = 0;
		int subScene = api.GetCurrentSubScene();
		Print("CKCTEST ==== start " + SCR_WorldEditorToolHelper.GetWorldPath());

		int layerId = CKC_Session.EnsureLayer(api, LAYER + "/Nested");
		array<string> layers = {};
		CKC_Session.Layers(api, layers);
		Expect(layers.Contains(LAYER) && layers.Contains(LAYER + "/Nested"), "nested layers are created and listed");
		foreach (string layer : layers)
		{
			Print("CKCTEST     layer " + layer);
		}

		api.BeginEntityAction("CK Collab self test");

		IEntitySource spawn = api.CreateEntity("{5A2220DD0C16958B}Prefabs/MP/Spawning/SpawnPoint_US.et", string.Empty, layerId, null, "10 1 10", "0 45 0");

		IEntitySource shape = api.CreateEntity("PolylineShapeEntity", string.Empty, layerId, null, "20 1 20", vector.Zero);
		if (shape)
		{
			for (int p = 0; p < 3; p++)
			{
				api.CreateObjectArrayVariableMember(shape, null, "Points", "ShapePoint", p);
				int offset = p * 5;
				api.SetVariableValue(shape, { new ContainerIdPathEntry("Points", p) }, "Position", offset.ToString() + " 0 " + p.ToString());
			}
		}

		IEntitySource box = api.CreateEntity("GenericEntity", "CKC_Test_Box", layerId, null, "30 1 30", vector.Zero);
		if (box)
		{
			IEntityComponentSource mesh = api.CreateComponent(box, "Hierarchy");
			Expect(mesh != null, "component added");
			IEntitySource child = api.CreateEntity("GenericEntity", string.Empty, layerId, box, "0 2 0", vector.Zero);
			Expect(child != null, "child created");
		}

		//--- Identity of objects across edits
		if (spawn && box)
		{
			EntityID spawnId = spawn.GetID();
			EntityID boxId = box.GetID();
			Expect(spawnId != boxId, "objects have distinct ids");
			api.SetVariableValue(spawn, null, "coords", "12 1 12");
			Expect(spawn.GetID() == spawnId, "id unchanged after a move");
			Expect(api.FindEntityByID(spawnId) == spawn, "object found again by id");
			Expect(api.GetEntitySubsceneLayer(subScene, spawn) == LAYER + "/Nested", "layer of an object");
			Expect(!spawn.GetParent(), "a top level object has no parent");
			if (box.GetNumChildren() > 0)
				Expect(box.GetChild(0).GetParent() != null, "a child has a parent");
		}

		//--- Layer locks must not prevent the sync from editing
		api.LockEntityLayer(subScene, layerId);
		Expect(api.IsEntityLayerLocked(subScene, layerId), "layer locked");
		api.UnlockEntityLayer(subScene, layerId);
		Expect(!api.IsEntityLayerLocked(subScene, layerId), "layer unlocked");

		IEntitySource spawnCopy = RoundTrip(api, spawn, layerId, "prefab instance");
		IEntitySource shapeCopy = RoundTrip(api, shape, layerId, "polyline");
		IEntitySource boxCopy = RoundTrip(api, box, layerId, "entity with component and child");

		if (spawnCopy)
			Lists(api, spawnCopy);

		if (spawnCopy)
			api.DeleteEntity(spawnCopy);

		if (shapeCopy)
			api.DeleteEntity(shapeCopy);

		if (boxCopy)
			api.DeleteEntity(boxCopy);

		RealPrefabs(api, layerId);

		api.EndEntityAction("CK Collab self test");
		api.DeleteSubsceneFolder(subScene, LAYER + "/Nested");
		api.DeleteSubsceneFolder(subScene, LAYER);

		ActiveLayerChecks(api);

		Print("CKCTEST ==== end, " + m_iFailures.ToString() + " failure(s)");
	}
}
#endif // WORKBENCH
