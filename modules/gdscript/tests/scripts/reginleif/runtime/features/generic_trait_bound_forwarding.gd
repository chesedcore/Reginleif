class Widget:
	impl ForwardMakeable:
		static func make() -> String:
			return "widget"

	impl ForwardCounted:
		static func count() -> int:
			return 1

class Holder[T: impl ForwardMakeable]:
	func build() -> String:
		return inner::T()

	static func inner[V: impl ForwardMakeable]() -> String:
		return V.make()

func inner[T: impl ForwardMakeable]() -> String:
	return T.make()

func explicit[T: impl ForwardMakeable]() -> String:
	return inner::T()

func twice[T: impl ForwardMakeable]() -> String:
	return explicit::T()

func superset[T: impl ForwardMakeable + ForwardCounted]() -> String:
	return inner::T()

func class_bound[T: Widget]() -> String:
	return inner::T()

func take[T: impl ForwardMakeable](_value: T) -> String:
	return T.make()

func inferred[T: impl ForwardMakeable](value: T) -> String:
	return take(value)

func test():
	print(explicit::[Widget]())
	print(twice::[Widget]())
	print(superset::[Widget]())
	print(class_bound::[Widget]())
	print(inferred(Widget.new()))
	print(Holder.new::[Widget]().build())
