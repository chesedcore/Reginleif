class Box[T]:
	pass

class Middle[T] extends Box[T]:
	pass

class Leaf[T] extends Middle[T]:
	pass

func test():
	var box: Box[String] = Leaf.new::[String]()
	var _leaf: Leaf[int] = box