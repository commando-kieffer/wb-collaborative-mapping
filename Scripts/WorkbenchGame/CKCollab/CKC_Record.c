#ifdef WORKBENCH
//! Turns an entity source into text lines and back. Server and client never interpret them.
//!
//! E|h <class> <prefab> <name> [<child index>]     (tab separated)
//! v <variable> <value>          l <variable> <item> <item> ...      n <variable>
//! o <variable> <class> ... )    a <variable> ( m <class> ... ) ... )
//! k <component class> <occurrence> ... )                             h ... )
//!
//! Only what differs from the prefab is written: an untouched prefab instance is its E line and position.
class CKC_Record
{
	static const int MAX_DEPTH = 10;

	//------------------------------------------------------------------------------------------------
	static string Escape(string text)
	{
		text.Replace("\\", "\\\\");
		text.Replace("\t", "\\t");
		text.Replace("\n", "\\n");
		return text;
	}

	//------------------------------------------------------------------------------------------------
	static string Unescape(string text)
	{
		if (!text.Contains("\\"))
			return text;

		string result;
		int length = text.Length();
		for (int i = 0; i < length; i++)
		{
			string letter = text.Substring(i, 1);
			if (letter == "\\" && i + 1 < length)
			{
				i++;
				letter = text.Substring(i, 1);
				if (letter == "t")
					letter = "\t";
				else if (letter == "n")
					letter = "\n";
			}

			result += letter;
		}

		return result;
	}

	//------------------------------------------------------------------------------------------------
	static void Fields(string line, notnull array<string> fields)
	{
		fields.Clear();
		line.Split("\t", fields, false);
	}

	//------------------------------------------------------------------------------------------------
	static string Field(notnull array<string> fields, int index)
	{
		if (index >= fields.Count())
			return string.Empty;

		return fields[index];
	}

	//------------------------------------------------------------------------------------------------
	static int Hash(string layer, notnull array<string> lines)
	{
		int hash = layer.Hash();
		foreach (string line : lines)
		{
			hash = hash * 31 + line.Hash();
		}

		return hash;
	}

	//------------------------------------------------------------------------------------------------
	static bool Same(notnull array<string> first, notnull array<string> second)
	{
		if (first.Count() != second.Count())
			return false;

		for (int i = 0, count = first.Count(); i < count; i++)
		{
			if (first[i] != second[i])
				return false;
		}

		return true;
	}

	//------------------------------------------------------------------------------------------------
	// Reading
	//------------------------------------------------------------------------------------------------
	static void Serialize(notnull IEntitySource source, notnull array<string> lines)
	{
		lines.Insert("E\t" + source.GetClassName() + "\t" + PrefabOf(source) + "\t" + Escape(source.GetName()));
		Contents(source, PrefabSource(source), true, lines, 0);
	}

	//------------------------------------------------------------------------------------------------
	static string PrefabOf(notnull BaseContainer source)
	{
		BaseContainer ancestor = source.GetAncestor();
		if (!ancestor)
			return string.Empty;

		string path = ancestor.GetResourceName();
		if (!path.EndsWith(".et"))
			return string.Empty;

		return path;
	}

	//------------------------------------------------------------------------------------------------
	//! \return what the object looks like when freshly placed, null if it is not a prefab instance
	protected static IEntitySource PrefabSource(notnull IEntitySource source)
	{
		if (PrefabOf(source).IsEmpty())
			return null;

		return source.GetAncestor().ToEntitySource();
	}

	//------------------------------------------------------------------------------------------------
	//! \param base the same object in the prefab, null if it does not come from one
	//! \param created the receiver creates this object at the origin, so its position is always written
	protected static void Contents(IEntitySource source, IEntitySource base, bool created, array<string> lines, int depth)
	{
		Variables(source, base, lines, 0, created);
		Components(source, base, lines);

		if (depth >= MAX_DEPTH)
			return;

		int inherited;
		if (base)
			inherited = base.GetNumChildren();

		for (int i = 0, count = source.GetNumChildren(); i < count; i++)
		{
			BaseContainer node = source.GetChild(i);
			if (!node)
				continue;

			IEntitySource child = node.ToEntitySource();
			if (!child)
				continue;

			IEntitySource childBase;
			if (i < inherited && base.GetChild(i))
				childBase = base.GetChild(i).ToEntitySource();

			if (childBase && childBase.GetClassName() != child.GetClassName())
				childBase = null;

			//--- A child of the prefab comes back with the prefab: only its changes matter
			string prefab;
			bool fromPrefab = childBase != null;
			if (!fromPrefab)
			{
				prefab = PrefabOf(child);
				childBase = PrefabSource(child);
			}

			array<string> nested = {};
			Contents(child, childBase, !fromPrefab, nested, depth + 1);
			if (fromPrefab && nested.IsEmpty())
				continue;

			lines.Insert("h\t" + child.GetClassName() + "\t" + prefab + "\t" + Escape(child.GetName()) + "\t" + i.ToString());
			lines.InsertAll(nested);
			lines.Insert(")");
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static IEntityComponentSource FindComponent(IEntitySource source, string className, int occurrence)
	{
		if (!source)
			return null;

		int found;
		for (int i = 0, count = source.GetComponentCount(); i < count; i++)
		{
			IEntityComponentSource component = source.GetComponent(i);
			if (!component || component.GetClassName() != className)
				continue;

			if (found == occurrence)
				return component;

			found++;
		}

		return null;
	}

	//------------------------------------------------------------------------------------------------
	protected static void Components(IEntitySource source, IEntitySource base, array<string> lines)
	{
		map<string, int> seen = new map<string, int>();
		for (int i = 0, count = source.GetComponentCount(); i < count; i++)
		{
			IEntityComponentSource component = source.GetComponent(i);
			if (!component)
				continue;

			string className = component.GetClassName();
			int occurrence = seen.Get(className);
			seen.Set(className, occurrence + 1);

			IEntityComponentSource original = FindComponent(base, className, occurrence);
			array<string> values = {};
			Variables(component, original, values, 0);

			//--- Untouched components of the prefab come back with the prefab itself
			if (values.IsEmpty() && original)
				continue;

			lines.Insert("k\t" + className + "\t" + occurrence.ToString());
			lines.InsertAll(values);
			lines.Insert(")");
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void Variables(BaseContainer source, BaseContainer base, array<string> lines, int depth, bool keepTransform = false)
	{
		if (depth > MAX_DEPTH)
			return;

		for (int i = 0, count = source.GetNumVars(); i < count; i++)
		{
			//--- "editor" only says how the object is drawn in the editor
			string name = source.GetVarName(i);
			if (name == "components" || name == "editor")
				continue;

			DataVarType type = source.GetDataVarType(i);
			if (type == DataVarType.OBJECT)
			{
				ObjectVariable(source, base, name, lines, depth);
				continue;
			}

			if (type == DataVarType.OBJECT_ARRAY)
			{
				ObjectArrayVariable(source, base, name, lines, depth);
				continue;
			}

			if (!source.IsVariableSetDirectly(name))
				continue;

			//--- The position is passed when creating: it is then never left to the prefab
			bool compare = base && !(keepTransform && IsTransform(name)) && base.GetVarIndex(name) >= 0;

			string text;
			if (ReadValue(source, name, type, text))
			{
				string original;
				if (compare && ReadValue(base, name, type, original) && original == text)
					continue;

				lines.Insert("v\t" + name + "\t" + Escape(text));
				continue;
			}

			array<string> items = {};
			if (!ReadList(source, name, type, items))
				continue;

			array<string> originals = {};
			if (compare && ReadList(base, name, type, originals) && Same(items, originals))
				continue;

			string line = "l\t" + name;
			foreach (string item : items)
			{
				line += "\t" + Escape(item);
			}

			lines.Insert(line);
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void ObjectVariable(BaseContainer source, BaseContainer base, string name, array<string> lines, int depth)
	{
		bool direct = source.IsVariableSetDirectly(name);
		BaseContainer item = source.GetObject(name);
		BaseContainer original;
		if (base && base.GetVarIndex(name) >= 0)
			original = base.GetObject(name);

		if (!item)
		{
			if (direct && (!base || original))
				lines.Insert("n\t" + name);

			return;
		}

		bool sameClass = original && original.GetClassName() == item.GetClassName();
		if (!sameClass)
			original = null;

		array<string> nested = {};
		Variables(item, original, nested, depth + 1);
		if (nested.IsEmpty() && (sameClass || !direct))
			return;

		lines.Insert("o\t" + name + "\t" + item.GetClassName());
		lines.InsertAll(nested);
		lines.Insert(")");
	}

	//------------------------------------------------------------------------------------------------
	protected static void ObjectArrayVariable(BaseContainer source, BaseContainer base, string name, array<string> lines, int depth)
	{
		BaseContainerList list = source.GetObjectArray(name);
		if (!list)
			return;

		BaseContainerList originals;
		if (base && base.GetVarIndex(name) >= 0)
			originals = base.GetObjectArray(name);

		int count = list.Count();
		bool changed;
		if (originals)
			changed = originals.Count() != count;
		else
			changed = source.IsVariableSetDirectly(name);

		//--- Members are compared with the prefab as long as the classes match from the start,
		//--- which is exactly what the receiving side keeps (see ApplyObjectArray)
		bool aligned = originals != null;
		array<string> members = {};
		for (int i = 0; i < count; i++)
		{
			BaseContainer member = list.Get(i);
			if (!member)
				continue;

			BaseContainer original;
			if (aligned && i < originals.Count())
				original = originals.Get(i);

			if (!original || original.GetClassName() != member.GetClassName())
			{
				original = null;
				aligned = false;
				if (originals)
					changed = true;
			}

			array<string> nested = {};
			Variables(member, original, nested, depth + 1);
			if (!nested.IsEmpty())
				changed = true;

			members.Insert("m\t" + member.GetClassName());
			members.InsertAll(nested);
			members.Insert(")");
		}

		if (!changed)
			return;

		lines.Insert("a\t" + name);
		lines.InsertAll(members);
		lines.Insert(")");
	}

	//------------------------------------------------------------------------------------------------
	protected static string Number(float value)
	{
		return value.ToString(-1, 6);
	}

	//------------------------------------------------------------------------------------------------
	protected static string Triple(vector value)
	{
		return Number(value[0]) + " " + Number(value[1]) + " " + Number(value[2]);
	}

	//------------------------------------------------------------------------------------------------
	static bool ReadValue(BaseContainer source, string name, DataVarType type, out string text)
	{
		if (type == DataVarType.BOOLEAN)
		{
			bool flag;
			if (!source.Get(name, flag))
				return false;

			if (flag)
				text = "1";
			else
				text = "0";

			return true;
		}

		if (type == DataVarType.INTEGER || type == DataVarType.FLAGS)
		{
			int number;
			if (!source.Get(name, number))
				return false;

			text = number.ToString();
			return true;
		}

		if (type == DataVarType.SCALAR)
		{
			float scalar;
			if (!source.Get(name, scalar))
				return false;

			text = Number(scalar);
			return true;
		}

		if (type == DataVarType.STRING)
			return source.Get(name, text);

		if (type == DataVarType.RESOURCE_NAME)
		{
			ResourceName resource;
			if (!source.Get(name, resource))
				return false;

			text = resource;
			return true;
		}

		if (type == DataVarType.VECTOR3)
		{
			vector triple;
			if (!source.Get(name, triple))
				return false;

			text = Triple(triple);
			return true;
		}

		if (type == DataVarType.COLOR)
		{
			Color color = new Color();
			if (!source.Get(name, color))
				return false;

			text = Number(color.R()) + " " + Number(color.G()) + " " + Number(color.B()) + " " + Number(color.A());
			return true;
		}

		return false;
	}

	//------------------------------------------------------------------------------------------------
	static bool ReadList(BaseContainer source, string name, DataVarType type, notnull array<string> items)
	{
		if (type == DataVarType.STRING_ARRAY)
		{
			array<string> strings = {};
			if (!source.Get(name, strings))
				return false;

			items.InsertAll(strings);
			return true;
		}

		if (type == DataVarType.RESOURCE_NAME_ARRAY)
		{
			array<ResourceName> resources = {};
			if (!source.Get(name, resources))
				return false;

			foreach (ResourceName resource : resources)
			{
				items.Insert(resource);
			}

			return true;
		}

		if (type == DataVarType.INTEGER_ARRAY)
		{
			array<int> numbers = {};
			if (!source.Get(name, numbers))
				return false;

			foreach (int number : numbers)
			{
				items.Insert(number.ToString());
			}

			return true;
		}

		if (type == DataVarType.BOOLEAN_ARRAY)
		{
			array<bool> flags = {};
			if (!source.Get(name, flags))
				return false;

			foreach (bool flag : flags)
			{
				if (flag)
					items.Insert("1");
				else
					items.Insert("0");
			}

			return true;
		}

		if (type == DataVarType.SCALAR_ARRAY)
		{
			array<float> scalars = {};
			if (!source.Get(name, scalars))
				return false;

			foreach (float scalar : scalars)
			{
				items.Insert(Number(scalar));
			}

			return true;
		}

		if (type == DataVarType.VECTOR3_ARRAY)
		{
			array<vector> triples = {};
			if (!source.Get(name, triples))
				return false;

			foreach (vector triple : triples)
			{
				items.Insert(Triple(triple));
			}

			return true;
		}

		return false;
	}

	//------------------------------------------------------------------------------------------------
	// Writing
	//------------------------------------------------------------------------------------------------
	static IEntitySource Create(notnull WorldEditorAPI api, int layerId, notnull array<string> lines)
	{
		if (lines.IsEmpty())
			return null;

		array<string> fields = {};
		Fields(lines[0], fields);
		string what = Field(fields, 2);
		if (what.IsEmpty())
			what = Field(fields, 1);

		string name = Unescape(Field(fields, 3));
		IEntitySource source = api.CreateEntity(what, name, layerId, null, vector.Zero, vector.Zero);
		if (!source && !name.IsEmpty())
			source = api.CreateEntity(what, string.Empty, layerId, null, vector.Zero, vector.Zero);

		if (!source)
			return null;

		if (!name.IsEmpty() && source.GetName() != name)
			api.RenameEntity(source, name);

		int pos = 1;
		ApplyContents(api, source, layerId, lines, pos);
		return source;
	}

	//------------------------------------------------------------------------------------------------
	protected static bool Opens(string line)
	{
		return line.StartsWith("o\t") || line.StartsWith("a\t") || line.StartsWith("m\t") || line.StartsWith("k\t") || line.StartsWith("h\t");
	}

	//------------------------------------------------------------------------------------------------
	//! Stops on the ")" that closes the block whose opening line was already consumed
	protected static void SkipBlock(array<string> lines, inout int pos)
	{
		int depth = 0;
		while (pos < lines.Count())
		{
			string line = lines[pos];
			if (line == ")")
			{
				if (depth == 0)
					return;

				depth--;
			}
			else if (Opens(line))
			{
				depth++;
			}

			pos++;
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void ApplyContents(WorldEditorAPI api, IEntitySource source, int layerId, array<string> lines, inout int pos)
	{
		ApplyVariables(api, source, null, lines, pos);

		array<string> fields = {};
		while (pos < lines.Count())
		{
			Fields(lines[pos], fields);
			string kind = Field(fields, 0);
			if (kind == "k")
			{
				pos++;
				string className = Field(fields, 1);
				IEntityComponentSource component = FindComponent(source, className, Field(fields, 2).ToInt());
				if (!component)
					component = api.CreateComponent(source, className);

				if (component)
					ApplyVariables(api, component, null, lines, pos);
			}
			else if (kind == "h")
			{
				pos++;
				IEntitySource child;
				int index = Field(fields, 4).ToInt();
				if (index < source.GetNumChildren() && source.GetChild(index))
					child = source.GetChild(index).ToEntitySource();

				if (child && child.GetClassName() != Field(fields, 1))
					child = null;

				if (!child)
				{
					string what = Field(fields, 2);
					if (what.IsEmpty())
						what = Field(fields, 1);

					child = api.CreateEntity(what, Unescape(Field(fields, 3)), layerId, source, vector.Zero, vector.Zero);
				}

				if (child)
					ApplyContents(api, child, layerId, lines, pos);
			}
			else
			{
				return;
			}

			SkipBlock(lines, pos);
			pos++;
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static void ApplyVariables(WorldEditorAPI api, BaseContainer top, array<ref ContainerIdPathEntry> path, array<string> lines, inout int pos)
	{
		array<string> fields = {};
		while (pos < lines.Count())
		{
			Fields(lines[pos], fields);
			string kind = Field(fields, 0);
			string name = Field(fields, 1);
			if (kind == "v")
			{
				pos++;
				api.SetVariableValue(top, path, name, Unescape(Field(fields, 2)));
			}
			else if (kind == "l")
			{
				pos++;
				ApplyList(api, top, path, fields);
			}
			else if (kind == "n")
			{
				pos++;
				api.ClearVariableValue(top, path, name);
			}
			else if (kind == "o")
			{
				pos++;
				ApplyObject(api, top, path, name, Field(fields, 2), lines, pos);
				SkipBlock(lines, pos);
				pos++;
			}
			else if (kind == "a")
			{
				pos++;
				ApplyObjectArray(api, top, path, name, lines, pos);
				SkipBlock(lines, pos);
				pos++;
			}
			else
			{
				return;
			}
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static BaseContainer Resolve(BaseContainer top, array<ref ContainerIdPathEntry> path)
	{
		BaseContainer current = top;
		if (!path)
			return current;

		foreach (ContainerIdPathEntry entry : path)
		{
			if (entry.Index < 0)
			{
				current = current.GetObject(entry.PropertyName);
			}
			else
			{
				BaseContainerList list = current.GetObjectArray(entry.PropertyName);
				if (!list || entry.Index >= list.Count())
					return null;

				current = list.Get(entry.Index);
			}

			if (!current)
				return null;
		}

		return current;
	}

	//------------------------------------------------------------------------------------------------
	protected static array<ref ContainerIdPathEntry> Extend(array<ref ContainerIdPathEntry> path, string name, int index)
	{
		array<ref ContainerIdPathEntry> result = {};
		if (path)
		{
			foreach (ContainerIdPathEntry entry : path)
			{
				result.Insert(new ContainerIdPathEntry(entry.PropertyName, entry.Index));
			}
		}

		result.Insert(new ContainerIdPathEntry(name, index));
		return result;
	}

	//------------------------------------------------------------------------------------------------
	protected static void ApplyObject(WorldEditorAPI api, BaseContainer top, array<ref ContainerIdPathEntry> path, string name, string className, array<string> lines, inout int pos)
	{
		BaseContainer holder = Resolve(top, path);
		if (!holder)
			return;

		BaseContainer item = holder.GetObject(name);
		if (!item || item.GetClassName() != className)
		{
			api.CreateObjectVariableMember(top, path, name, className);
			holder = Resolve(top, path);
			if (!holder || !holder.GetObject(name))
				return;
		}

		ApplyVariables(api, top, Extend(path, name, -1), lines, pos);
	}

	//------------------------------------------------------------------------------------------------
	protected static int MemberCount(BaseContainer top, array<ref ContainerIdPathEntry> path, string name)
	{
		BaseContainer holder = Resolve(top, path);
		if (!holder)
			return 0;

		BaseContainerList list = holder.GetObjectArray(name);
		if (!list)
			return 0;

		return list.Count();
	}

	//------------------------------------------------------------------------------------------------
	protected static string MemberClass(BaseContainer top, array<ref ContainerIdPathEntry> path, string name, int index)
	{
		BaseContainer holder = Resolve(top, path);
		if (!holder)
			return string.Empty;

		BaseContainerList list = holder.GetObjectArray(name);
		if (!list || index >= list.Count() || !list.Get(index))
			return string.Empty;

		return list.Get(index).GetClassName();
	}

	//------------------------------------------------------------------------------------------------
	protected static void ApplyObjectArray(WorldEditorAPI api, BaseContainer top, array<ref ContainerIdPathEntry> path, string name, array<string> lines, inout int pos)
	{
		array<string> fields = {};
		int index = 0;
		while (pos < lines.Count())
		{
			Fields(lines[pos], fields);
			if (Field(fields, 0) != "m")
				break;

			pos++;
			string className = Field(fields, 1);

			//--- From the first difference on, everything is created anew
			if (index < MemberCount(top, path, name) && MemberClass(top, path, name, index) != className)
			{
				for (int stale = MemberCount(top, path, name) - 1; stale >= index; stale--)
				{
					api.RemoveObjectArrayVariableMember(top, path, name, stale);
				}
			}

			if (MemberClass(top, path, name, index) != className)
				api.CreateObjectArrayVariableMember(top, path, name, className, index);

			if (MemberClass(top, path, name, index) == className)
				ApplyVariables(api, top, Extend(path, name, index), lines, pos);

			SkipBlock(lines, pos);
			pos++;
			index++;
		}

		for (int extra = MemberCount(top, path, name) - 1; extra >= index; extra--)
		{
			api.RemoveObjectArrayVariableMember(top, path, name, extra);
		}
	}

	//------------------------------------------------------------------------------------------------
	protected static string FormatList(array<string> items, int style)
	{
		string text;
		foreach (int index, string item : items)
		{
			if (index > 0)
			{
				if (style == 0)
					text += ",";
				else
					text += " ";
			}

			if (style == 2 || style == 3)
				text += "\"" + item + "\"";
			else
				text += item;
		}

		if (style == 3)
			text = "{" + text + "}";

		return text;
	}

	//------------------------------------------------------------------------------------------------
	//! The text format SetVariableValue expects for lists is not documented: write, read back, retry
	static void ApplyList(WorldEditorAPI api, BaseContainer top, array<ref ContainerIdPathEntry> path, array<string> fields)
	{
		string name = Field(fields, 1);
		array<string> items = {};
		for (int i = 2, count = fields.Count(); i < count; i++)
		{
			items.Insert(Unescape(fields[i]));
		}

		for (int style = 0; style < 4; style++)
		{
			api.SetVariableValue(top, path, name, FormatList(items, style));

			BaseContainer holder = Resolve(top, path);
			if (!holder)
				return;

			array<string> now = {};
			ReadList(holder, name, holder.GetDataVarType(holder.GetVarIndex(name)), now);
			if (Same(items, now))
			{
				if (style > 0)
					Print("CK Collab: list '" + name + "' written with format " + style.ToString(), LogLevel.DEBUG);

				return;
			}
		}

		Print("CK Collab: could not copy the list '" + name + "'", LogLevel.WARNING);
	}

	//------------------------------------------------------------------------------------------------
	// Transform only changes are applied in place
	//------------------------------------------------------------------------------------------------
	static bool IsTransform(string name)
	{
		return name == "coords" || name == "angles" || name == "angleX" || name == "angleY" || name == "angleZ" || name == "scale";
	}

	//------------------------------------------------------------------------------------------------
	static void SplitTransform(notnull array<string> lines, notnull array<string> rest, notnull map<string, string> transform)
	{
		int depth = 0;
		bool nested = false;
		array<string> fields = {};
		foreach (string line : lines)
		{
			if (depth == 0 && !nested && line.StartsWith("v\t"))
			{
				Fields(line, fields);
				if (IsTransform(Field(fields, 1)))
				{
					transform.Set(Field(fields, 1), Unescape(Field(fields, 2)));
					continue;
				}
			}

			if (Opens(line))
			{
				depth++;
				if (line.StartsWith("k\t") || line.StartsWith("h\t"))
					nested = true;
			}
			else if (line == ")")
			{
				depth--;
			}

			rest.Insert(line);
		}
	}
}
#endif // WORKBENCH
