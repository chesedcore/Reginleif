const FIVE = 5

class Hero:
	impl IsCheckNamed {}

class SubHero extends Hero:
	pass

class Box[T]:
	var item: T

class Probe[T]:
	func check(value: Variant) -> bool:
		return value is T

func is_a[T](value: Variant) -> bool:
	return value is T

func const_is[T]() -> bool:
	return FIVE is T

func test():
	print("builtin")
	print(is_a::[int](1))
	print(is_a::[int]("a"))
	print(is_a::[int](null))

	print("class")
	print(is_a::[Hero](Hero.new()))
	print(is_a::[Hero](SubHero.new()))
	print(is_a::[SubHero](Hero.new()))
	print(is_a::[RefCounted](Hero.new()))
	print(is_a::[Node](Hero.new()))

	print("generic class")
	print(is_a::[Box[int]](Box.new::[int]()))
	print(is_a::[Box[int]](Box.new::[String]()))

	print("class parameter")
	var probe := Probe.new::[String]()
	print(probe.check("a"))
	print(probe.check(1))

	print("constant operand")
	print(const_is::[int]())
	print(const_is::[String]())

	print("one trait")
	print(is_a::[impl IsCheckNamed](1))
	print(is_a::[impl IsCheckNamed]("a"))
	print(is_a::[impl IsCheckNamed](Hero.new()))
	print(is_a::[impl IsCheckNamed](SubHero.new()))
	print(is_a::[impl IsCheckNamed](1.5))
	print(is_a::[impl IsCheckNamed](null))

	print("two traits")
	var number: Variant = 1
	var text: Variant = "a"
	print(number is impl IsCheckNamed + IsCheckCounted)
	print(text is impl IsCheckNamed + IsCheckCounted)

	print("typed containers")
	var named: Array[impl IsCheckNamed] = [1, "a", null]
	var plain: Array = [1, "a"]
	print(named.size())
	print(is_a::[Array[impl IsCheckNamed]](named))
	print(is_a::[Array[impl IsCheckNamed]](plain))
	print(is_a::[Array[impl IsCheckCounted]](named))
