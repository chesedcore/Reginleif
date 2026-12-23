class Box[T]:
	pass

class Middle[T] extends Box[T]:
	pass

class Leaf[T] extends Middle[T]:
	pass

func unbox[V](_box: Box[V]) -> V:
	return null

func check_types() -> void:
	var _x: int = unbox(Leaf.new::[int]())

func test() -> void:
	print("ok")