class Box[T]:
	pass

class Middle[T] extends Box[T]:
	pass

class Leaf[T] extends Middle[T]:
	pass

func unbox[V](_box: Box[V]) -> V:
	return null

func test():
	var _s: String = unbox(Leaf.new::[int]())