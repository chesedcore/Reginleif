# Reginleif Engine
hello hello! Reginleif (pronounced, 'rain-leaf') is a little fork made for me and my friends! 'twas made because GDScript was a *little* lacking, and i discovered i had the free will to do things my way! what *is* my way, you ask? well, i've always had a love-hate relationship with GDScript. i truly love the rapid iteration capabilities it offers, but ah well, it lacks a *few* features, *ahem*, to help build the kind of systems heavy games i want to make.

tell ya what, mate. while writing gdscript across half a decade, it felt like my dumbass was being forced to accept a tradeoff that the developers had made. the tradeoff being that the language optimised the developer experience for the first fifty hours of gamedev, and did so by horribly compromising on the next thousand.

i need to feel confident in the code that i write as i am indeed human and make mistakes! sound reasonable? hey, same, we might become good friends then!

## Who is this for?
certainly not for everyone! that's pretty intentional.

this fork is, first and foremost, for me, and my group of friends i hang out with and make games with.

but that's not enough to know if YOU, random stranger (perhaps) would be into this project. so let's talk about that.

this fork is for devs who LIKE gdscript's workflow, engine integration and rapid iteration cycles, but are at their limits (like i) by the limits of the static analysis and the type system. it is aimed at devs building larger, or perhaps longer term projects where compile-time guarantees matter more than maintaining beginner simplicity, who don't want to be told 'har har har har just use C#'

this fork will NOT aim to preserve GDScript as an extremely simplistic dynamic scripting language.

i strongly recommend turning on the static typing error in the project settings. you know which one, riiiight?

## Get started
Compile the engine by `git clone`ing this repository, use `pip install scons` to install `scons`, then compile by typing in just `scons`. Should take a little bit of time. 

If you don't want to go through the hassle of all that, I periodically throw a few prebuilt binaries in the releases section on the right. Ideally, there should be backwards compatibility with projects that use strongly typed GDScript, but back-compat is not the biggest prio for me, even if it *is* a priority.

**It is not guaranteed that the latest release matches nightly.** Compile yourself for the latest version or request another release if it seems too stale.

## Shit I want to add
- sum types
- errors as values
- exhaustive pattern matching
- structs

## Shit I added
- type narrowing
- generics
- nested types
- completely optional braces {} based scoping
- traits
- typed callables
- typed signals
- shorthand lambda syntax
- extra annotations
- dedicated (non-hacky) node-based component system
- user-facing decompilation
- function extraction
- some minor syntax niceties
- some nontrivial optimisations
- some PRs I merged that targeted upstream

## How to use the shit I added

### Type Narrowing
Not a feature you 'use' per se, but static analysis now becomes smarter.
`is Type` type checks now 'narrow' the type in their branch.

```gdscript
var x := get_node(...)
if x is Node2D:
    print(x.position)
```
This marks the third line to be type unsafe in vanilla GDScript, and this can even be seen in the editor, as the line number on the left side of the code editor becomes unlit, showing that the analyser could not prove type safety. It even triggers UNSAFE_PROPERTY_ACCESS and related warnings! 
But this is a problem, because, this operation provably IS safe, so the warning is misleading! it only executes if x is that type, and thus, x's type gets 'narrowed.'

This fork is narrowing aware! It does indeed narrow the above case, along with the following cases:

```gdscript
if x is Node2D and x.get_position().x > 20:
```

```gdscript
if x is not Node2D: return
print(x.position)
```

```gdscript
if x is not Node2D:
    pass
else:
    print(x.position)
```
All the above cases become narrow-aware and thus type safe, along with full code complete! This extends to `is Trait` style checks too (discussed soon in this doc).

### Generics

a feature that lets you specify the type of a variable with a placeholder, usually `T`, where that `T` is usually meant to be replaced later on with a 'concrete type'. 

currently, generics are TYPE-ERASED, which means they reduce to `Variant` in the actual runtime. all of the correctness heavywork is done by cranking static analysis up to the max. soon i intend to reify them, so correctness extends to runtime too.

#### Class-level Generics

declare a class level generic by stating it alongside the class_name identifier in your `class_name` declaration, wrapped in `[brackets]`

```gdscript
class_name Box[T]
```

and then use the generic parameter as a type anywhere in the class body:
```gdscript
class_name Box[T]

var val: T

func _init(arg: T) -> void:
	val = arg
```

multiple parameters are also allowed in the declaration, as such:

```gdscript
class_name Result[T, E]
```

now, you can instance a Box by using the constructor as such:

```gdscript
func _ready() -> void:
	var b := Box.new("waltuh...")
```
Static analysis magically infers that `b` is a `Box[String]`. Assigning `var x: Node = b.val` will give you a compile-time error. try it out!

you can set an "upper bound" on the generics, which are type constraints placed on that generic.
```gdscript
class_name Box[T: Node3D]
```
now you can no longer pass Node2Ds into Box, as T only accepts Node3Ds and its children:
```gdscript
var b := Box.new(AnimatedSprite2D.new())
#compile-time error!
```

to check if a generic is a certain concrete type, you can perform `if x is int:` style comparisons.
```gdscript
func balls(x: T) -> void:
	if x is int: print(x)
```

!!however!! because generics are type-erased as of now, `if x is Box[int]` gets erased to `if x is Box` during the runtime. Please match on the actual value like such: `if x is Box and x.val is int` for now. Yes, this is a problem, and I will address this soon.

#### Function-level generics

to declare function-level generics, you can list them after the function name identifier in `[brackets]`:
```gdscript
func balls[U, V](input: U) -> V:
```

these generics are usually infered via arguments that are passed in automagically.

however, in case you want to explicitly pass in the types for these generic parameters, you may use the
turbobrick `::[]` for this. some of you might be familiar with a similar construct from a certain language.

calling `balls()` with explicit types:
```gdscript
balls::[int, float](32)
```

in case your function only takes in only one function level generic, you may omit the `[brackets]`:
```gdscript
succ::int(32)
```

however, in 90% of cases, you will probably not need the turbobrick, as inference magics away the types for you.

### exporting generics
There are times when you'd rather want to export members set on a generic class. 

Surely you've tried to do this:
```gdscript
class_name Box[T] extends Node
@export var boxed: T
#^^^^^^^^^^^^^^^^^^^ error!
```
The error will state that you cannot prove that T is a serialisable type and thus you cannot export T.

To fulfill this, you **must set an upper bound** on T as something that is serialisable (a built-in, a Resource, a Node, or an enum, as Godot puts it).
For an example:
```gdscript
class_name Box[T: Resource] extends Node
               #  ^^^^^^^^^ since T must be a Resource, T is serialisable
@export var boxed: T
#no errors!
```

Now you can attach this script to a Node and make it active on the editor:
```gdscript
@export var box: Box[Shader] #summons an Export Box where you can fill in the value of boxed restricted to Shaders
```
This is a rather new feature, and I've tried my best to iron out any correctness bugs, but if you see any, please open issues!

### full nested typing

you remember how you could not make an `Array[Dictionary[StringName, Resource]]` in vanilla gdscript?
the reins are unlocked and you can go batshit crazy with your type tetris now:

```gdscript
var x: Array[Dictionary[Node2D, Array[Dictionary[Resource, StringName]]]]
#(please don't actually go that crazy for the sake of future you)
```

a caveat is that arrays/dicts that are typed to generics `[T]` don't have methods that take in `T`. they still want a `Variant` like in vanilla GDScript. of course, all these are planned to be addressed, but that's how it is for now.

### completely optional braces{} based scoping

This is now possible:
```gdscript
func _ready() -> void {
	#your code goes here
}
```

However, funnily enough, **this is not supported**:
```gdscript
func _ready() -> void
{
	#your code
}
```
this is because the `NEWLINE` token forces the parser into an ambiguous position that is very hard to solve without somehow breaking abstract functions. so just use KnR braces if you intend to use this feature lol

oh, yeah! you can skip the `pass` keyword when using braces for empty blocks. this is completely legal:
```gdscript
func _ready() -> void {}
```

A very unfortunate consequence of optional braces and then whitespace scoping being able to be mixed is that monstrous abominations straight out of Dante's Inferno are possible:
```gdscript
func _ready() -> void {
	var x := 3
	if x > 3 {
		print("6")
	} else:
		print("7")
}
```

have fuuun with that!

### Traits
Traits are a feature that let you specify compile-time contracts of behaviour to either your own types or (as a form of ad-hoc polymorphism) apply them to Godot's existent types. This feature is extremely similar to what is known as 'interfaces' in other languages, and is heavily inspired by a certain other programming language's implementation of traits.

**Traits cannot have generics applied on them yet.** This will be addressed soon.

#### how to declare a trait
you can only declare a trait in a new file. create a new gdscript file (a new extension is not required), and write `trait` followed by the name of the trait:
```gdscript
trait Rollable
```
you can then specify the "contract" associated with this trait, i.e, the required signature that a type implementing this trait must have:

```gdscript
trait Rollable

func roll() -> void
func is_rolling() -> bool
```

now any type that wants to implement this trait must necessarily implement a `roll()` method and a `is_rolling()` method, as was specified by the trait contract.

#### how to implement a trait
you can 'implement'(`impl`) a trait `for` a target type with this syntax: `impl TraitName for TargetType:`
```gdscript
class_name Balls

impl Rollable for Balls:
	func roll() -> void: print("ow")
	func is_rolling() -> bool: return false
```

this allows you to call `x.roll()` on an `x` that is of the type `Balls`. 

you can only implement a trait in:
- the file that the trait is declared in, or
- the target class' file that the trait targets

you can target *any* type in the engine for a trait. 
this quite literally means you can implement a trait for very commonly used built-in types, like `int`.

as an example:
```gdscript
trait ExtInt
func min(other: int) -> int

impl ExtInt for int:
	func min(other: int) -> int:
		return mini(self, other)
```
this code grants any `int` the ability to call the method `min`:
```gdscript
func _ready() -> void:
	print(3.min(2)) #prints 2
```
of course, you can use this to confer methods to anything in the engine, such as `String` or `Node`.

#### trait bounds
you can narrow the parameters that a function can accept by "bounding" its inputs or outputs by a trait using the `impl Trait` bound syntax:
```gdscript
func only_rollables[T: impl Rollable](x: T) -> T:
```
now this function accepts and returns any T that implements `Rollable`. multiple bounds can be described as such: `impl Rollable + ExtInt`.

to have a variable that accepts any type that implements a trait:
```gdscript
var t: impl Rollable
```
this bounds `t` to only accepting values that `impl Rollable`.

#### default methods
you can implement default methods for traits to give any class implementing that trait the option to implement that method or not. if they don't, the default is used instead. the use cases for this are that you can use this to hack some duck-typed behaviour using `self`, or give the target access to a composed function that combines the functions that they implement.

you can specify a default implementation by simply writing it as the  method signature's body:
```gdscript
trait Rollable
func roll() -> void:
	print(self, " is rolling")
func is_rolling() -> bool
```
now a target need only implement `is_rolling()`, and `roll()` will be implemented by default for them.

#### type tests
you can test for traits at runtime using `is TraitName` as you would with `is` checks for classes.
```gdscript
func _on_body_entered(body: PhysicsBody2D) -> void:
	if body is Rollable: body.roll()
```

#### impl shorthands
for convenience, if you are implementing a trait in its trait file, you can omit the name of the trait in the `impl` block.
```gdscript
trait Rollable
impl for Balls:
	pass
```
this is the same as `impl Rollable for Balls`.

similarly, you can omit the name of the type target that the trait is being implemented for (along with the `for` keyword) when you are implementing a trait for a class in its own class file.
```gdscript
class_name Balls
impl Rollable:
	pass
```
this is the same as `impl Rollable for Balls`, of course.

#### static vs dynamic dispatch
using a generic to bound a trait counts as static dispatch:
```gdscript
func thing[T: impl Rollable](y: T) -> void:
	var x: T
```
this forces y and x to become the same type concrete in actual code. this is recommended over dynamic dispatch for performance reasons.

however, using the `impl Rollable` itself as a type parameter results in it being counted as dynamic dispatch.
```gdscript
func thing(y: impl Rollable) -> void:
	var x: impl Rollable
```
these are both dynamically dispatched types, so x and y are allowed to be different concrete types. it is more flexible but owing to dyn dispatch is less performant.

i invite you to read the source in modules/gdscript/gdscript_trait_analyzer for a more thorough rundown on how this works. behind the hood, dynamic trait dispatch creates a hidden generic to facilitate passing generic args. of course, you can always ask me for implementation details too.

### typed callables
Typed callables are a feature that let you assign "typedness" to your `Callable` objects. This means that once a `Callable` is typed, it is impossible to pass in the wrong number of the arguments, or the wrong type of arguments, for correctness purposes. Sadly, this was not possible in vanilla Godot, ah well, because the `Callable` signature erases arguments at its creation and call boundary.

#### typed callable syntax
`Callable` by itself is the stock 'type-erased' lambda that Godot uses.
`Callable[] -> void` is a lambda that takes in no arguments, and returns nothing (void).
`Callable[]` is a lambda that takes in no arguments, and returns nothing, similar to the above. It is a shorter way to write the above, simply omit the return type for void returns :)
`Callable[int]` is a lambda that takes in exactly 1 int, and returns nothing.
`Callable[int, int]` is a lambda that takes in exactly two ints, and returns nothing.
`Callable[int] -> String` is a lambda that takes in 1 int, and returns a String.

use `.call()` to invoke these typed lambdas, as you would in stock Godot. `.call()` and `.callv()` are currently type checked for correctness :>

#### wacky typed callable signature morphing behaviour
In order to maintain correctness with `.bind()` and `.unbind()`, these functions 'morph' the signature of the typed callable:
```gdscript
var callable: Callable[String] -> String = some_func
var callable_after_bind: Callable[] -> String = callable.bind(some_str)
```
`.bind()` knocks off an argument...

```gdscript
var callable: Callable[] -> String = some_func
var callable_after_unbind: Callable[Variant] -> String = callable.unbind(1)
```
and `.unbind()` slots in a `Variant` placeholder in place of the unbound arg.

### typed signals
Type your signals as you normally would in vanilla Godot and they are now properly type checked! Similar to the typed callables from above, additionally, `.connect()` and `.emit()` are now type checked properly :>
Typed signals work in close sequence with typed callables. When passing in a func whose origin can be explicitly identified from context, you'll get proper type checking as is expected!

```gdscript
signal something_happened(what: int)

func _ready() -> void {
	something_happened.emit("aaa") #error!
	something_happened.connect(func(x: String) -> void: print(x)) #error!
}
```

There's not really much else to this feature besides a bit more gimped static analysis, ah hah.

### lambda syntax shorthand
Are you also INCREDIBLY fucking tired like me of having to state the exact argument type and the return type to go along with having to turn on "untyped declaration" error? Weeeell, I've tried to fix that!

inspired from a certain other language (it's a running joke atp), you can now have 'smart' lambdas that automatically 'know what you mean' by inferring the argument type and the return type from the flow of context!

quite simply! use `|` to wrap in your arguments, and then write the actual expr. For example, `|x| x` would be, "take in x, return x".
```gdscript
var a: Callable[int] -> int = |y| y                             #takes an int, returns an int 
var b: Callable[] = || print(3)                                 #takes nothing, returns nothing
var c: Callable[String, String] -> int = |x, y| int(x) + int(y) #takes two strings, returns an int 
```
If the types cannot be inferred, you can also use `: Type` on the arguments (as is usual) to force a type.

You can use `{}` to have multiple statements:
```gdscript
var a: Callable[int] -> int = |x| { var b := 2; return x + b }
```

#### why the fuck would you do that?
It's just syntactical sugar. Consider a bit of a contrived example, a lambda to sort custom on an array of numbers. on vanilla godot, you'd have to do:
```gdscript
arr.sort_custom(func(a: int, b: int) -> bool: return a < b)
```

Now, with this shorthand, you can do:
```gdscript
arr.sort_custom(|a, b| a < b)
```
In reality these usages are very context specific owing to the nature of lambdas being closures intended to capture surrounding context.

I personally believe that non-clunky lambdas are a huuuge plus for usability.

### extra annotations
I don't like that the Node tree reference access system is held up by nothing but duck-typing, sooo I've decided to add some annotations to make it a little saner to use.

#### `@attach_to()`
Use it as such:
```gdscript
@attach_to(Control)
class_name Balls extends Node
```
This makes it so that `Balls` can only be attached as a child of a `Control` node and nothing else, and static analysis treats `get_parent()` as magically returning a `Control`. This contract is statically checked at start-up time by the scene tree and will fail if this contract is violated in debug builds!

I consider it a 'proof of interface' that makes `get_parent()` a lot less of a footgun.

You can use `@attach_to(impl Trait)` to make it so that it attaches to a node fulfilling that trait bound.

There's a few new annotations too that are specific to another feature that I'll explain in the next section.

### dedicated (non-hacky) node-based component system
In this section, we'll talk about two new nodes, `Composer` and `Component`. if you want to skip out on motivation just go read the [Composer and Components](#spawning-a-component) part of the readme.

#### motivation
I had a bit of a quarrel about how dogshit `get_parent()` is in general with a teammate, who REALLY preferred easy 'drag-and-drop' componentisation using the scene tree. She genuinely hated having to define an external contract on another node by attaching a new script and just normally using dependency injection, instead preferring to use the foot-facing grapeshot cannon that is `get_parent()`.

##### but monarch, what the fuck is so wrong with `get_parent()`?

nothing, *as a function*. the problem is what it makes you do with it. look at this very normal piece of godot:
```gdscript
#health.gd, a "component" you drag onto things
func _ready() -> void:
	var body := get_parent() as CharacterBody2D
	body.velocity = Vector2.ZERO
```
notice, this script has an invisible requirement! "oi, my parent must be a CharacterBody2D, or i explode," that requirement is written down **nowhere**. not in the type system, not in the editor, not in the scene dock, not in your players' hands. It lives in your smelly cramped head, and in the head of whoever you told in discord 4 months ago lmao

sooo what happens next?

- you hit F6 to test the scene on its own, blah blah. parent is a `Window`. `as` thundercunts the value into `null`. crashes on the next line, nowhere near the actual mistake, as is tradition.
- you wrap the body in a `Node2D` called "Visuals" to organise the tree. every `get_parent()` underneath it is now wrong, and you don't know which ones violate this unless you manually check everything... fuck.
- a teammate drags `health.gd` onto a `StaticBody2D`. no error until that exact code path runs. maybe in a playtest. maybe in front of someone. someone who could be your target player!
- you write `get_parent().get_parent()` once. we've all done it. i'm so sorry dude.

the real issue is that `get_parent()` makes your code depend on **where a node sits in the tree** instead of **what it can do**. position is the most fragile thing in a scene file, since it's the thing you rearrange constantly. and because it returns a plain `Node`, static analysis can't help you. every line after it is unsafe, and you can see the editor give up on it.

godot's own advice is "call down, signal up", and it's good advice! :D `get_parent()` is a way of calling *up*, which is the direction the engine (by documentation lmao) itself tells you not to go.

##### ok but why did she want it then?

because she's not wrong about the *workflow!* dragging a `Health` node onto an enemy and having it just work is genuinely the best way to compose behaviour in godot, nod nod. the scene tree is a great component system with one missing piece, ah well, that the component has no way to say what it needs from its host, so the only tool left is, ah well, guessing.

dependency injection fixes the safety problem but costs her the drag-and-drop, so she (reasonably) hated it.

the goal is to keep the drag-and-drop and make the guess a **checked contract!**. that's what `@attach_to` does in small, and what `Composer` and `Component` do in full! (along with a few other annotations that I will discuss)

##### Spawning a Component
A `Component` is a node that can only exist under a `Composer` meaningfully. If you tried to add it as a child of a plain node, it'll automatically spawn a Composer parent for you first.

##### Components and hosts
The Component has a Node variable called `host` that is injected into it via the Composer. That `host`, is the node that the Composer is attached to.

For example:
```
Node2D
-- Composer
-- -- Component
```
In that setup above, the Component's `host` variable, will resolve to the `Node2D`. The Composer grabs that parent, and shoves it into the Component's host. You don't need to `get_parent()` to get access to whatever `host` this structure is attached to, simply access the `host`.

##### Virtual methods on Components
Component has its own versions of `_ready` and `_process` and the other goodstuff that you already know about. Of course, `_ready` and such also exist for niche cases, but I'd recommend you use these instead:

1. `_on_attach()` instead of `_ready()`
2. `_on_detach()` instead of `_exit_tree()`
3. `_tick(delta: float)` instead of `_process(delta: float)`
4. `_physics_tick(delta: float)` instead of `_physics_process(delta: float)`

Well, what is the difference?

Twenty nodes with their own `_process` will all execute the code in `_process` within their own nodes. This is slower.

Twenty components with their own `_tick` will not execute their own `_tick` callbacks, the Composer instead will execute these callbacks for all of the components that are attached to it. This is, of course, faster, because it's only one node executing all these callbacks by themselves! It's an analogue to ECS if you know about those.

In order to continuously spin the Node2D, I'd write this on my component:
```gdscript
class_name Rotato extends Component

func _tick(delta: float) -> void {
	host.rotation += 30 * delta
}
```
Hit play, and then watch it rotate. Wheee!

Notice that this is duck-typed still. `host` is a Node, which may or may not have a `.rotation` property on it. Hmm, what can we do about that?

##### `@attach_to` in a Component
When you use `@attach_to` in a component, it works differently, meaning, "apply this restriction to the composer responsible," NOT "this component can only be attached to that node".

This is very convenient, because it lets us break free of the duck typing pitfall from our earlier code.
```gdscript
@attach_to(Node2D)
class_name Rotato extends Component

func _tick(delta: float) -> void {
	host.rotation += 30 * delta
}
```
`host` is now magically treated to be a `Node2D` instead because of the `@attach_to(Node2D)` contract. Which has a `.rotation` component, and therefore, it is no longer duck typed! iiisn't that great?

##### `@requires` for absolute requirement
Imagine we want a component that must necessarily require another component to function. You can indicate this hard dependency using `@requires`:
```gdscript
class_name Book extends Component

@requires var pen: Pen
```
You don't need to initialise this `pen` variable, as the Composer will do that for you automatically. 
This restriction is statically checked by the editor, much like how `@attach_to` is. 
You must provide a `Pen` sibling to this `Book` node.

##### `@if_present` for conditional requirement
This indicates an optional, soft dependency on another component.
```gdscript
class_name Missile extends Component

@if_present var modifier: Modifier
```
`modifier` will be `null` if it's not present as a sibling. It is optional, so it is on you to check it.

##### checking if components exist from the composer
The composer can check if a certain component is on it or not. Use the `get_component[T: Component]()` function present on the composer for it:
```gdscript
class_name Example extends Composer

func _ready() -> void {
	var rotato := get_component::[Rotato]()
	print(rotato)
}
```
This will print the `Rotato` component if a Component node of that class exists under this composer.

And thaaaat's pretty much it for the composition system!

### user facing decompilation
Click on the new Reginleif tab, then hit the 'View decompilation...' on the script editor to see a decompilation of your script, with all the opcodes involved! Pretty good for people who know what they're missing around with. 

### extract function
In a function, select some piece of code, then hit `ctrl`+`alt`+`M` to open up a dialogue box to extract that piece of code away into another function. It's an immensely handy shortcut :> Of course, this can also be accessed from the Reginleif tab. 

### syntactical sugar

#### fluent multiline chaining
in vanilla gdscript, you needed `\` if you were chaining methods across multiple lines:
```gdscript
stage                          \
  .query()                     \
  .both_sides()                \
  .and_then(draw_2)
```

i have removed the need for this ugly `\`. you can now chain methods freely across multiple lines:
```gdscript
stage                          
  .query()                     
  .both_sides()                
  .and_then(draw_2)
```
and things shall simply work.

#### optimisations
Though not the express goal of Reginleif, performance is always good, so we take what we can get. Reginleif is faster than vanilla Godot, outperforming vanilla GDScript by 300-450% on pathological benchmarks and 30~% in a real game. These benchmarks can be ran for yourself in the /bench directory.

most people aren't really interested in the technical side of perf, so I'll keep this brief:
- local variables in function calls now reuse previously used, and now assuredly free stack slots instead of naively allocating new ones. This can be turned off in the project settings.
- compiler discarded away property access type info... the runtime had no idea what it was accessing and thus had to query classDB on every set/get. this info is now baked into the compile-time whenever sufficient type info is available, skipping a bunch of runtime bullshit. property set/get is now a lot faster!
- small-ish functions on the same script/inheritance tree that are safe to inline are now inlined aggressively. This is a significant boost to speed, as it completely skips call overhead from several different layers of abstractions. Probably the single biggest boost to raw execution speed in this fork. This can be turned off in the project settings.

#### fun PRs that have been merged that aren't upstream
Thanks to being a fork and not a transpiler or a gdextension, I have quite a bit of power, some power that I'll gladly let you experience for yourself, wink wink.
I thank these contributors from upstream from the bottom of my heart for their work:
- Hilderin's and ColinSORourke's PR-116368, `Fix Tool Script behaviors requiring restart`, has been merged, and will let you make toolscripts that just work on the go without needing you to restart the editor.
- yahkr's PR-84018, `Add the ability to expose nodes for direct access in instantiated scenes`, lets you create 'exposed nodes', which are nodes that you can expose to the scene tree when their scene is instantiated. It's like the editable children feature, but much more scoped and powerful. Try it out, it makes for much better scene architecture!
- ydeltastar's PR-99927, `Improve the material preview in the inspector` makes the 3D editor preview a lot better, actually showing what the object would look like in an environment.

This list will be snipped off as these PRs eventually get merged upstream.

### This is a non standard, and experimental fork.
Look, I'm just one unemployed college kid, alright? I'm human, I make mistakes, blah blah, this is the part where I tell you, hey, this fork is only actively used by like 10~ or so people. There COULD be bugs. I ask you report them, please. Sometimes there are periods when I go on for long periods without bugfixing or developing, and that's usually because I have either exams, a game jam or some other project of mine coming up.

I'm a game developer just like you. I make games all the time. Making games clashes with working on this project. Understandable, yeah? 
Hopefully you like it too when the developer of an engine fork makes games with said fork himself?

## Backwards compat breaks
There are none known so far that have not been fixed. Yay!

## Motivation
Why not contribute to Godot upstream itself? Well, I WANT to. But I have a few issues with that...

0. GDScript dev team and I will probably never see eye-to-eye. We are solar systems apart with our philosophy towards languages. In what way, you ask? Ah, let me ramble a bit. I generally believe that beginner-friendliness should not come at the cost of correctness or large-scale scalability. The language should *let you grow.* I also think that this difference in interests is fine, that's what the magic of open source is. 
1. I want traits, sum types, exhaustive matching, structs (and not in the "just make object leaner" way), PROPER ERROR HANDLING, tuples, stronger static guarantees, hell I'd even be delighted if GDScript dropped dynamic typing altogether, as I largely consider that to be a beginner trap. I am very glad that the Godot project is at least open-source, so that I may leech off of upstream and add my own changes. This project exists as a 'here you go!' for people who want the same rapid-iteration power GDScript is known for while allowing expression of stronger invariants, without bending knees to C#.
2. Godot PR review is GLACIAL. By glacial I do mean INSANELY GLACIAL. New features take YEARS to be accepted. The dev team actually just hates it when you touch `core`. I won't pretend they're evil and do it just because they're lazy or something (cough cough Redot), they have very real reasons to take as much time as they take, Godot being the backbone of millions of indie gamedevs around. but obviously I'm unhappy with the pace, so I'll go ahead implementing some of these myself.
3. I want the freedom to make mistakes with my PRs. Speaking of which...
4. If I had a Rust dependency later on like Cranelift to enable JITs, I want a platform to be able to do that.
5. I also just want to have fun adding silly little things! Professionalism is the antithesis of fun. I want the freedom to add a little life to the engine.
6. Lastly, I have an amazing group of gamedev friends who have a vested interest in this specific project. 

## Lmao why not c#
because i don't wanna. if you want to, good! go ahead.

## you should've waited for GDType/Big Core Rewrite/Godot 5/Weekly Steel Ball Run
i don't wanna. i prioritise usability now. i'm not saying GDType and shit are bad, i'm saying i'm an impatient kid.

### Let's be friends!
Hey, if you liked my work, seriously, we can hang out! Let's be friends! Discord: monarch_zero

## special thanks
- the Free Will dev team, for stress-testing this fork
- polanas, for lending me compute for compilation, and helping benchmark bottlenecks
- Hannah (jmejuniper) for the awesome custom-built icon for this fork!
- regulars in InboundShovel discord's godot channel for being awesome
- regulars in the Godot discord's #gdscript-discuss channel for bouncing around ideas
- godot upstream for getting me into gamedev in the first place
- you!
