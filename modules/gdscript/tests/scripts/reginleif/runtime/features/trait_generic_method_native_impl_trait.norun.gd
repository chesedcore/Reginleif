trait TgChildFinder

func get_children_of_type[T]() -> Array[T]

impl TgChildFinder for Node:
	func get_children_of_type[T]() -> Array[T]:
		var children: Array[T] = []
		for child in get_children():
			if child is T:
				children.append(child)
		return children
