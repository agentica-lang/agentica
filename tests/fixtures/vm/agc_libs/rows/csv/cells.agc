## A derivation of a package module, which an importer names as `@Derive(Cells.csv)`: a value and its header.

## The fields as one CSV line.
@Derivation(csv)
def to_csv[T](value: T) -> String
  cells: List[String] = []
  comptime for field in T.members
    cells = cells.push("#{value[field]}")
  end

  cells.join(",")
end

## The field names as a CSV header.
@Derivation(csv)
def csv_header[T]() -> String
  names: List[String] = []
  comptime for field in T.members
    names = names.push(field.name)
  end

  names.join(",")
end
