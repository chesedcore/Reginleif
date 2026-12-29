func test():
	var root := Node.new()
	root.add_child(Node2D.new())
	root.add_child(Node.new())
	root.add_child(Sprite2D.new())

	var spatial := root.get_children_of_type::Node2D()
	print(spatial.size())
	print(spatial.get_typed_class_name())

	var sprites := root.get_children_of_type::Sprite2D()
	print(sprites.size())
	print(sprites.get_typed_class_name())

	print(root.get_children_of_type::Node().size())
	root.free()
