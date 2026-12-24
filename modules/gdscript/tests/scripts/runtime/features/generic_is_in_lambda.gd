class Probe[T]:
	func checker() -> Callable:
		return func(value: Variant) -> bool: return value is T

func check[T](value: Variant) -> bool:
	var outer := func() -> bool:
		var inner := func() -> bool: return value is T
		return inner.call()
	return outer.call()

func test():
	print(check::[int](1))
	print(check::[int]("a"))
	var probe := Probe.new::[String]()
	var checker := probe.checker()
	print(checker.call("a"))
	print(checker.call(1))
