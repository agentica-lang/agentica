def test_passes() -> Result[Void]
  Test.eq(1 + 1, 2)
end

def test_skips_on_this_machine() -> Result[Void]
  puts("not shown for a skip")
  return Test.skip("no NeuronCore\non this machine") if 1 > 0

  Test.eq(1, 2)
end

def test_skips_through_try() -> Result[Void]
  try Test.skip("")
  Test.eq(1, 2)
end

def test_an_assertion_failed_first() -> Result[Void]
  _ = Test.eq(1, 2)
  Test.skip("too late")
end

def test_skips_and_returns_an_error() -> Result[Void]
  skipped = Test.skip("checked")
  Test.eq(skipped.message, "skipped: checked")
end

def test_a_dropped_skip_then_a_failed_assertion() -> Result[Void]
  _ = Test.skip("dropped")
  Test.eq(1, 2)
end

def test_a_dropped_skip_then_an_error() -> Result[Void]
  _ = Test.skip("dropped")
  error("a real error")
end

def test_a_task_skipped_then_the_test_fails() -> Result[Void]
  helper = Task.spawn do Test.skip("in a task") end
  _ = Task.await(helper)
  Test.eq(1, 2)
end

def test_a_task_left_running_at_the_skip() -> Result[Void]
  Task.spawn do Task.sleep(60000) end
  Test.skip("too early")
end

def test_a_dropped_skip_then_an_error_of_its_kind() -> Result[Void]
  _ = Test.skip("dropped")
  error("not the skip", kind: "test.skipped")
end
