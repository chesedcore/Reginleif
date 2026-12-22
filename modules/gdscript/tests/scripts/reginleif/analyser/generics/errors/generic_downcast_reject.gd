class Box[T]:
	pass

class Middle[T] extends Box[T]:
	pass

class Leaf[T] extends Middle[T]:
	pass

func test() -> void:
	var box: Box[int] = Leaf.new::[int]()
	var _leaf: Leaf[int] = box
	print("ok")