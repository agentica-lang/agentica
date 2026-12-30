## What a library client keeps between questions (stdlib/analysis.agc): the settings of the machine and the buffers
## that stand in for files. The value is immutable: `update` and `close` give a new one, and a question reads the one
## it is given, so tasks may share a session and ask it at once. Each question builds its Workspace from the buffers
## and runs the stages; the `generation` counts the changes. The `cache` (cache.agc) holds the roots that `refresh`
## linked and checked and the files it parsed: a question uses what is still valid and computes the rest, so the
## answers are the same with any cache.

import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Overlay from "../modules/overlay"
import SourceFile from "../syntax/source_file"
import Cache from "cache"
import Front from "front"

## The settings, the buffers, the number of changes made to them and the cache.
struct Session
  settings: Env.Settings
  buffers: List[Overlay.Buffer]
  generation: Int
  cache: Cache.Cache
end

## A session over the disk of `settings` with the text of each file of `texts` (a path and the text that stands in for
## it).
def open(settings: Env.Settings, texts: Map[String, String]) -> Session
  session = Session(settings: settings, buffers: [], generation: 0, cache: Cache.empty())
  for path in texts.keys
    session = update(session, path, texts[path])
  end

  session
end

## `session` with `text` as the content of the file `path`, whether or not the disk has it. Two spellings of one file
## are one buffer.
def update(session: Session, path: String, text: String) -> Session
  settings = session.settings
  buffer = Overlay.buffer(settings.workspace, settings.env.windows, path, SourceFile.Read.Text(text))
  session.with(buffers: Overlay.put(session.buffers, buffer), generation: session.generation + 1)
end

## `session` without the buffer of `path`: the disk answers for the file again.
def close(session: Session, path: String) -> Session
  settings = session.settings
  kept = Overlay.remove(session.buffers, settings.workspace, settings.env.windows, path)
  session.with(buffers: kept, generation: session.generation + 1)
end

## `session` with the program of the file `path` linked and checked in its cache, and the files it reads parsed there,
## so the questions that follow reuse them. Only what the files and buffers now say is kept: a root whose modules did
## not change is not checked again, and a module whose text did not change is not parsed again. A file that cannot be
## loaded or linked leaves the cache as it was. The cache belongs to one line of sessions: run one `refresh` at a time
## and keep the session it returns (the cache has no merge of two).
def refresh(session: Session, path: String) -> Session
  session.with(cache: Front.refresh(session.cache, path, asking(session, [path])))
end

## The root that the cache of `session` holds for the file `path`, as the last `refresh` of it left it.
def entry(session: Session, path: String) -> Optional[Cache.Root]
  known = asking(session, [path]).workspace.real_path.call(path)
  return none if !known.ok?

  Cache.root_of(session.cache, known.unwrap!)
end

## `session` with the cache of `root` alone in place of its own cache. The buffers stay. A later `refresh` or question
## about the file of `root` takes the program from it when the files still say what they said, else it checks again as
## usual, taking what the unchanged modules left.
def adopt(session: Session, root: Cache.Root) -> Session = session.with(cache: Cache.alone(root))

## The settings that a question about the files `paths` runs with: those of the session, over a Workspace that answers
## for its buffers, whichever way `paths` spells their files.
def asking(session: Session, paths: List[String]) -> Env.Settings
  settings = session.settings
  buffers = Overlay.asked(session.buffers, settings.workspace, settings.env.windows, paths)
  settings.with(workspace: Overlay.over(settings.workspace, buffers))
end

## `asking` for a search over many `paths`, without resolving each one: a search puts the buffers first and drops a
## file of the disk with the canonical path of one of them (query/symbol_paths.agc), so only a path with the name of a
## buffer may be a file that the disk lacks.
def searching(session: Session, paths: List[String]) -> Env.Settings
  windows = session.settings.env.windows
  names = Set.new(session.buffers.map do |held: Overlay.Buffer| file_name(held.names.key, windows) end)
  asking(session, paths.select do |path: String| names.include?(file_name(path, windows)) end)
end

## Whether a buffer stands in for the file `path`.
def buffered?(session: Session, path: String) -> Bool
  settings = session.settings
  Overlay.holds?(session.buffers, settings.workspace, settings.env.windows, path)
end

private

def file_name(path: String, windows: Bool) -> String
  return Paths.last_part(path.replace("\\", "/")) if windows

  Paths.last_part(path)
end
