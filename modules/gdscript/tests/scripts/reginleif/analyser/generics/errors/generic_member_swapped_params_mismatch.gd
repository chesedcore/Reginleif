class Pair[T, U]:
	var first: T

func check[T, U](pair: Pair[U, T]):
	var _wrong: T = pair.first

func test():
	pass