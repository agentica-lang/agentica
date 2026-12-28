# The mark of a test file does not mean its tests, only their helpers.
@Native(pure, file)

module Inner
  def test_of_block(n: Int) -> Int = n
end

def helper(n: Int) -> Int = Inner.test_of_block(n) + 1

def test_helper() -> Result[Void] = Test.eq(helper(1), 2)
