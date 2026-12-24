func take(values: Array[impl IsCheckCounted]) -> void:
	print(values)

func test():
	var bad: Variant = [1, "a"]

	var assigned: Array[impl IsCheckCounted] = [7]
	assigned.assign(bad)
	print(assigned) # expect [7]

	var pushed: Array[impl IsCheckCounted] = [7]
	pushed.push_back(bad[1])
	print(pushed) # expect [7]

	var appended: Array[impl IsCheckCounted] = [7]
	appended.append_array(bad)
	print(appended) # expect [7]

	var values_source: Dictionary[String, impl IsCheckCounted] = {"ok": 7}
	values_source.assign({"no": "a"})
	print(values_source) # expect only "ok"

	var keys_source: Dictionary[impl IsCheckCounted, String] = {7: "ok"}
	keys_source.assign({"a": "no"})
	print(keys_source) # expect only 7

	var values := values_source.values()
	values.push_back(bad[1])
	print(values) # expect [7]

	var keys := keys_source.keys()
	keys.push_back(bad[1])
	print(keys) # expect [7]

	call("take", bad) # expect an error, and never [1, "a"]
