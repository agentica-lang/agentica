def main() -> Void
  path = System.executable()
  puts(path.length > 0)
  puts(System.executable() == path)
end
