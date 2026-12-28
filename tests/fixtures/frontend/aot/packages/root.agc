# Marks and calls over files: the refusals of a path dependency and of a fetched package name their file. The same name
# in three files is three functions.
import Helper from "helper"
import Mine from "pkg/mine/mine"
import Theirs from "pkg/theirs/theirs"

@Native(pure)
def same(n: Int) -> Int = Mine.same(n) + Theirs.same(n) + Helper.same(n)

@Native(pure)
def calls_text(n: Int) -> Int = Theirs.text(n) + Mine.text(n)

@Native(pure)
def calls_helper(n: Int) -> Int = Helper.text(n)

def main() -> Void
  puts(same(1) + calls_text(2) + calls_helper(3))
end
