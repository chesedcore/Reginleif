class Pair[T, U]:
	var first: T

class Flip[T, U] extends Pair[U, T]:
	pass

func check[T, U](flip: Flip[U, T]):
	var _first: T = flip.first

func test():
	print("ok")