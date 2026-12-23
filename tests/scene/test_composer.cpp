/**************************************************************************/
/*  test_composer.cpp                                                     */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

/// Hey! This file was created for the Reginleif fork! It's not part of Godot upstream.
/// Copyright (c) 2026 chesedcore (Monarch).
/// Licensed under the MIT License, same terms as the Godot engine.

#include "tests/test_macros.h"
#include "tests/test_utils.h"

TEST_FORCE_LINK(test_composer)

#include "scene/2d/node_2d.h"
#include "scene/main/component.h"
#include "scene/main/composer.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/script_language.h"
#include "modules/gdscript/gdscript.h"
#endif

namespace TestComposer {

struct Rig {
	Node2D* host = nullptr;
	Composer* composer = nullptr;
	Component* component = nullptr;

	Rig(bool p_with_component = true) {
		host = memnew(Node2D);
		composer = memnew(Composer);
		SceneTree::get_singleton()->get_root()->add_child(host);
		host->add_child(composer);
		if (p_with_component) {
			component = memnew(Component);
			composer->add_child(component);
		}
	}

	~Rig() {
		SceneTree::get_singleton()->get_root()->remove_child(host);
		memdelete(host);
	}
};

TEST_CASE("[SceneTree][Composer] class_is_a walks native chains") {
	CHECK(Composer::class_is_a("Node2D", "Node2D"));
	CHECK(Composer::class_is_a("Node2D", "CanvasItem"));
	CHECK(Composer::class_is_a("Node2D", "Node"));
	CHECK_FALSE(Composer::class_is_a("Node", "Node2D"));
	CHECK_FALSE(Composer::class_is_a("Node2D", "Control"));
	CHECK_FALSE(Composer::class_is_a("DefinitelyNotARealClass", "Node"));
	CHECK_FALSE(Composer::class_is_a(StringName(), "Node"));
}

TEST_CASE("[SceneTree][Composer] host_satisfies checks the host class") {
	Node2D* n2d = memnew(Node2D);
	Node* plain = memnew(Node);
	Vector<StringName> no_traits;
	String err;

	CHECK(Composer::host_satisfies(n2d, StringName(), no_traits, "test", err));
	CHECK(Composer::host_satisfies(n2d, "Node2D", no_traits, "test", err));
	CHECK(Composer::host_satisfies(n2d, "CanvasItem", no_traits, "test", err));

	err = String();
	CHECK_FALSE(Composer::host_satisfies(plain, "Node2D", no_traits, "test", err));
	CHECK_FALSE(err.is_empty());

	memdelete(n2d);
	memdelete(plain);
}

TEST_CASE("[SceneTree][Composer] host_satisfies traits go through trait_check") {
	Node2D* n2d = memnew(Node2D);
	Vector<StringName> traits;
	traits.push_back("Flying");
	String err;

	Composer::TraitCheckFn saved = Composer::trait_check;

	Composer::trait_check = nullptr;
	CHECK_FALSE(Composer::host_satisfies(n2d, StringName(), traits, "test", err));

	Composer::trait_check = [](const Node*, const StringName& p_trait) { return p_trait == StringName("Flying"); };
	CHECK(Composer::host_satisfies(n2d, StringName(), traits, "test", err));

	traits.push_back("Swimming");
	CHECK_FALSE(Composer::host_satisfies(n2d, StringName(), traits, "test", err));

	Composer::trait_check = saved;
	memdelete(n2d);
}

TEST_CASE("[SceneTree][Composer] host is wired up on parent and cleared on unparent") {
	Rig rig;
	CHECK(rig.composer->get_host() == rig.host);
	CHECK(rig.component->get_host() == rig.host);

	rig.host->remove_child(rig.composer);
	CHECK(rig.composer->get_host() == nullptr);
	CHECK(rig.component->get_host() == nullptr);

	rig.host->add_child(rig.composer);
	CHECK(rig.composer->get_host() == rig.host);
}

TEST_CASE("[SceneTree][Composer] component leaving the composer loses its host") {
	Rig rig;
	CHECK(rig.component->get_host() == rig.host);

	rig.composer->remove_child(rig.component);
	CHECK(rig.component->get_host() == nullptr);

	memdelete(rig.component);
	rig.component = nullptr;
}

TEST_CASE("[SceneTree][Composer] find_composer and get_component") {
	Rig rig;
	CHECK(Composer::find_composer(rig.host) == rig.composer);
	CHECK(rig.composer->get_component("Component") == rig.component);
	CHECK(rig.composer->get_component("Node2D") == nullptr);

	Node2D* bare = memnew(Node2D);
	CHECK(Composer::find_composer(bare) == nullptr);
	memdelete(bare);
}

TEST_CASE("[SceneTree][Composer] unconstrained components are always accepted") {
	Rig rig(false);
	Component* extra = memnew(Component);
	String err;
	CHECK(rig.composer->can_accept(extra, err));
	CHECK(Composer::host_accepts(rig.host, extra, err));
	memdelete(extra);
}

TEST_CASE("[SceneTree][Composer] composer's own extra_base constrains its host") {
	Rig rig(false);
	String err;

	rig.composer->set_extra_base("Node2D");
	CHECK(rig.composer->accepts_host(rig.host, err));

	rig.composer->set_extra_base("Control");
	err = String();
	CHECK_FALSE(rig.composer->accepts_host(rig.host, err));
	CHECK_FALSE(err.is_empty());

	rig.composer->set_extra_base(StringName());
	CHECK(rig.composer->accepts_host(rig.host, err));
}

TEST_CASE("[SceneTree][Composer] aggregate_constraints with bumfuck nothing to aggregate is empty") {
	Rig rig(false);
	StringName base;
	Vector<StringName> traits;
	String conflict;
	rig.composer->aggregate_constraints(nullptr, base, traits, conflict);
	CHECK(base == StringName());
	CHECK(traits.is_empty());
	CHECK(conflict.is_empty());
}

TEST_CASE("[SceneTree][Composer] get_contract_errors is A-OK for a good rig") {
	Rig rig;
	Vector<String> errors;
	rig.composer->get_contract_errors(errors);
	CHECK(errors.is_empty());
}

TEST_CASE("[SceneTree][Composer] warnings flag noncomponent children") {
	Rig rig(false);
	Node* intruder = memnew(Node);
	rig.composer->add_child(intruder);
	CHECK(rig.composer->get_configuration_warnings().size() > 0);
}

TEST_CASE("[SceneTree][Composer] extra_base proper updates and stuff") {
	Rig rig;
	Vector<String> errors;

	rig.composer->set_extra_base("Control");
	rig.composer->get_contract_errors(errors);
	CHECK_FALSE(errors.is_empty());

	errors.clear();
	rig.composer->set_extra_base("../");
	rig.composer->get_contract_errors(errors);
	CHECK_FALSE(errors.is_empty());
	CHECK(rig.composer->get_configuration_warnings().size() > 0);

	errors.clear();
	rig.composer->set_extra_base(StringName());
	rig.composer->get_contract_errors(errors);
	CHECK(errors.is_empty());
	CHECK(rig.composer->get_configuration_warnings().is_empty());
}

#ifdef MODULE_GDSCRIPT_ENABLED

struct Scripted {
	Vector<StringName> classes;
	HashMap<StringName, String> sources;
	HashMap<StringName, Ref<GDScript>> scripts;

	Node2D* host = nullptr;
	Composer* composer = nullptr;
	Array log;

	void define(const String& p_class, const Vector<String>& p_deps = Vector<String>(), const String& p_attach_extra = String(), const String& p_body = String()) {
		String decls;
		String state;
		for (const String& dep : p_deps) {
			const Vector<String> parts = dep.split(" ");
			decls += vformat("%s var %s: %s\n", parts[0], parts[1], parts[2]);
			state += vformat(R"( + ("" if %s != null else " no_%s"))", parts[1], parts[1]);
		}

		String src = vformat("class_name %s extends Component\n", p_class) + decls + p_body;
		src += "\nfunc _on_attach() -> void:\n";
		src += "\thost.get_meta(\"log\").append(\"+\" + String(name)" + state + ")\n";
		src += p_attach_extra;
		src += "\nfunc _on_detach() -> void:\n";
		src += "\thost.get_meta(\"log\").append(\"-\" + String(name)" + state + ")\n";

		classes.push_back(p_class);
		sources[p_class] = src;
	}

	Scripted() {
		GDScriptLanguage::get_singleton()->init();

		define("TcPlain");
		define("TcDep");
		define("TcNeedsDep", { "@requires dep TcDep" });
		define("TcTop", { "@requires mid TcMid" });
		define("TcMid", { "@requires dep TcDep" });
		define("TcOptional", { "@if_present dep TcDep" });
		define("TcLoopA", { "@requires b TcLoopB" });
		define("TcLoopB", { "@requires a TcLoopA" });
		define("TcAfterLoop", { "@requires a TcLoopA" });
		define("TcOnready", {}, "\thost.get_meta(\"log\").append(\"value=%d\" % value)\n", "@onready var value: int = 7\n");
		define("TcLookup", {}, "\tvar found := (get_parent() as Composer).get_component::[TcPlain]()\n\thost.get_meta(\"log\").append(\"found=%s\" % (found != null))\n");
		define("TcSpawner", {}, "\tvar script: GDScript = host.get_meta(\"spawn\")\n\tvar spawned: Component = script.new()\n\tspawned.name = \"Spawned\"\n\tget_parent().add_child(spawned)\n");
		define("TcTicker", {}, String(), "func _tick(_delta: float) -> void:\n\thost.get_meta(\"log\").append(\"tick \" + String(name))\n");
		define("TcNeedsControl");
		sources["TcNeedsControl"] = "@attach_to(Control)\n" + sources["TcNeedsControl"];

		for (const StringName& c : classes) {
			const String path = TestUtils::get_temp_path(String(c) + ".gd");
			Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
			REQUIRE(file.is_valid());
			file->store_string(sources[c]);
			file->close();
			ScriptServer::add_global_class(c, "Component", "GDScript", path, false, false);
		}
		for (const StringName& c : classes) {
			Ref<GDScript> script = ResourceLoader::load(ScriptServer::get_global_class_path(c));
			REQUIRE_MESSAGE((script.is_valid() && script->is_script_valid()), vformat("%s should compile.", c));
			scripts[c] = script;
		}

		host = memnew(Node2D);
		host->set_meta("log", log);
		composer = memnew(Composer);
		host->add_child(composer);
	}

	Component* make(const StringName& p_class, const String& p_name) {
		Component* c = memnew(Component);
		c->set_script(scripts[p_class]);
		c->set_name(p_name);
		return c;
	}

	Component* add(const StringName& p_class, const String& p_name) {
		Component* c = make(p_class, p_name);
		composer->add_child(c);
		return c;
	}

	void enter() { SceneTree::get_singleton()->get_root()->add_child(host); }
	void leave() { SceneTree::get_singleton()->get_root()->remove_child(host); }

	void clear() { log.clear(); }

	String take() {
		String out;
		for (int i = 0; i < log.size(); i++) {
			out += String(i > 0 ? ", " : "") + String(log[i]);
		}
		log.clear();
		return out;
	}

	~Scripted() {
		if (host != nullptr) {
			if (host->is_inside_tree()) {
				leave();
			}
			memdelete(host);
		}
		for (const StringName& c : classes) {
			ScriptServer::remove_global_class(c);
		}
	}
};

TEST_CASE("[SceneTree][Composer] without dependencies, attach follows scene order and detach is reverse of that") {
	Scripted s;
	s.add("TcPlain", "A");
	s.add("TcPlain", "B");
	s.add("TcPlain", "C");
	CHECK(s.take() == "");

	s.enter();
	CHECK(s.take() == "+A, +B, +C");
	s.leave();
	CHECK(s.take() == "-C, -B, -A");
}

TEST_CASE("[SceneTree][Composer] a dependency attaches first and detaches last") {
	Scripted s;
	s.add("TcNeedsDep", "User");
	s.add("TcDep", "Dep");

	s.enter();
	CHECK(s.take() == "+Dep, +User");
	s.leave();
	CHECK(s.take() == "-User, -Dep");
}

TEST_CASE("[SceneTree][Composer] dependency chains are followed aaaall the way down") {
	Scripted s;
	s.add("TcTop", "Top");
	s.add("TcMid", "Mid");
	s.add("TcDep", "Dep");

	s.enter();
	CHECK(s.take() == "+Dep, +Mid, +Top");
	s.leave();
	CHECK(s.take() == "-Top, -Mid, -Dep");
}

TEST_CASE("[SceneTree][Composer] only dependencies jump the queue") {
	Scripted s;
	s.add("TcPlain", "A");
	s.add("TcNeedsDep", "User");
	s.add("TcPlain", "B");
	s.add("TcDep", "Dep");

	s.enter();
	CHECK(s.take() == "+A, +B, +Dep, +User");
}

TEST_CASE("[SceneTree][Composer] @if_present orders when present and is null when absent") {
	SUBCASE("present") {
		Scripted s;
		s.add("TcOptional", "User");
		s.add("TcDep", "Dep");
		s.enter();
		CHECK(s.take() == "+Dep, +User");
	}
	SUBCASE("absent") {
		Scripted s;
		s.add("TcOptional", "User");
		s.enter();
		CHECK(s.take() == "+User no_dep");
	}
}

TEST_CASE("[SceneTree][Composer] a cycle attaches in scene order") {
	SUBCASE("A first") {
		Scripted s;
		s.add("TcLoopA", "A");
		s.add("TcLoopB", "B");
		s.enter();
		CHECK(s.take() == "+A, +B");
		s.leave();
		CHECK(s.take() == "-B, -A");
	}
	SUBCASE("B first") {
		Scripted s;
		s.add("TcLoopB", "B");
		s.add("TcLoopA", "A");
		s.enter();
		CHECK(s.take() == "+B, +A");
	}
}

TEST_CASE("[SceneTree][Composer] something depending on a cycle waits for the cycle") {
	Scripted s;
	s.add("TcAfterLoop", "After");
	s.add("TcLoopA", "A");
	s.add("TcLoopB", "B");

	s.enter();
	CHECK(s.take() == "+A, +B, +After");
}

TEST_CASE("[SceneTree][Composer] @onready is set by the time _on_attach runs") {
	SUBCASE("instantiated with the scene") {
		Scripted s;
		s.add("TcOnready", "A");
		s.enter();
		CHECK(s.take() == "+A, value=7");
	}
	SUBCASE("added at runtime") {
		Scripted s;
		s.enter();
		s.add("TcOnready", "A");
		CHECK(s.take() == "+A, value=7");
	}
}

TEST_CASE("[SceneTree][Composer] get_component sees a sibling lower in the scene") {
	Scripted s;
	s.add("TcLookup", "Lookup");
	s.add("TcPlain", "Plain");

	s.enter();
	CHECK(s.take() == "+Lookup, found=true, +Plain");
}

TEST_CASE("[SceneTree][Composer] leaving and re-entering attaches again in dependency order") {
	Scripted s;
	s.add("TcNeedsDep", "User");
	s.add("TcDep", "Dep");
	s.enter();
	s.clear();

	SUBCASE("the entire-ass host") {
		s.leave();
		s.clear();
		s.enter();
		CHECK(s.take() == "+Dep, +User");
	}
	SUBCASE("just the composer") {
		s.host->remove_child(s.composer);
		CHECK(s.take() == "-User, -Dep");
		s.host->add_child(s.composer);
		CHECK(s.take() == "+Dep, +User");
	}
}

TEST_CASE("[SceneTree][Composer] a single component can be removed and re-added") {
	Scripted s;
	s.add("TcPlain", "A");
	Component* b = s.add("TcPlain", "B");
	s.enter();
	s.clear();

	s.composer->remove_child(b);
	CHECK(s.take() == "-B");
	s.composer->add_child(b);
	CHECK(s.take() == "+B");

	s.composer->remove_child(b);
	s.clear();
	s.leave();
	CHECK_MESSAGE(s.take() == "-A", "A removed component must not detach twice.");
	memdelete(b);
}

TEST_CASE("[SceneTree][Composer] an optional dependency added late is wired up") {
	Scripted s;
	Component* user = s.add("TcOptional", "User");
	s.enter();
	CHECK(s.take() == "+User no_dep");

	Component* dep = s.add("TcDep", "Dep");
	CHECK(s.take() == "+Dep");
	CHECK(Object::cast_to<Component>(user->get("dep")) == dep);

	s.leave();
	CHECK(s.take() == "-User, -Dep");
}

TEST_CASE("[SceneTree][Composer] a component spawned during _on_attach attaches exactly once") {
	Scripted s;
	s.host->set_meta("spawn", s.scripts["TcPlain"]);
	s.add("TcSpawner", "Spawner");
	s.add("TcPlain", "Other");

	s.enter();
	const String entered = s.take();
	CHECK(entered.count("+Spawned") == 1);
	CHECK(entered.count("+Spawner") == 1);
	CHECK(entered.count("+Other") == 1);

	s.leave();
	CHECK(s.take().count("-Spawned") == 1);
}

TEST_CASE("[SceneTree][Composer] a failed host contract means no callbacks at all") {
	Scripted s;
	Component* bad = s.add("TcNeedsControl", "Bad");
	s.add("TcPlain", "Good");

	ERR_PRINT_OFF;
	s.enter();
	ERR_PRINT_ON;
	CHECK(s.take() == "+Good");
	CHECK(s.composer->get_component(s.scripts["TcNeedsControl"]) == nullptr);
	CHECK(bad->get_host() == s.host);

	s.leave();
	CHECK(s.take() == "-Good");
}

TEST_CASE("[SceneTree][Composer] ticks follow scene order and stop with the component") {
	Scripted s;
	Component* a = s.add("TcTicker", "A");
	s.add("TcTicker", "B");
	s.enter();
	s.clear();

	SceneTree::get_singleton()->process(0.1);
	CHECK(s.take() == "tick A, tick B");

	s.composer->move_child(a, 1);
	SceneTree::get_singleton()->process(0.1);
	CHECK(s.take() == "tick B, tick A");

	s.composer->remove_child(a);
	s.clear();
	SceneTree::get_singleton()->process(0.1);
	CHECK(s.take() == "tick B");
	memdelete(a);
}

#endif // MODULE_GDSCRIPT_ENABLED

} // namespace TestComposer
