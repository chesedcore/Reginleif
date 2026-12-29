func test():
	var node := Node.new()
	print(node.tg_default_is::[int](1))
	print(node.tg_default_is::[String](1))
	node.free()
