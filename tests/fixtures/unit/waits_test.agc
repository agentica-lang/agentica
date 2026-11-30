def main() -> Void
  Test.run([
    Test.test("waits") do
      Task.sleep(1500)
      ok()
    end,
  ])
end
