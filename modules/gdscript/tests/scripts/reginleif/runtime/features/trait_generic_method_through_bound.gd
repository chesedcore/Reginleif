class Thing:
	impl TgBoundTester:
		func tg_bound_is[T](value: Variant) -> bool:
			return value is T

func run(subject: impl TgBoundTester) -> void:
	print(subject.tg_bound_is::[int](1))
	print(subject.tg_bound_is::[String](1))

func test():
	run(Thing.new())
