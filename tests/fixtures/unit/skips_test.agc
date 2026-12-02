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

def test_skip_returns_an_error() -> Result[Void]
  skipped = Test.skip("checked")
  Test.eq(skipped.message, "skipped: checked")
end
