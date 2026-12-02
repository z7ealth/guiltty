defmodule Guiltty.Config do
  @moduledoc """
  Config as code: `~/.config/guiltty/config.exs` (or `$GUILTTY_CONFIG`) is
  plain Elixir, evaluated on start and again whenever it changes. See
  `priv/config.example.exs`.

  The file's modification time is checked every second. When it changes,
  the file is evaluated in a separate process (a broken config can't take
  this one down), merged over the defaults, and sent to subscribers as
  `{:config, config}`. If it raises or isn't a keyword list, the previous
  config stays: the full error goes to the log, and a one-line version
  (`"config.exs:4: theme: unknown name ..."`) to subscribers as
  `{:config_error, message}`, so the window can show it. It's sent again
  to every new subscriber until a config loads.

  A config is a map:

    * `:theme` - a `Guiltty.Theme`
    * `:font` - `%{family: "monospace", size: 14}`
    * `:keys` - `%{action => [key]}`, see `Guiltty.Keymap.parse_key/1`
    * `:scrollback` - rows each tab keeps (applies to tabs opened after a
      change)
    * `:cursor` - `%{style: :block | :bar | :underline, blink: boolean,
      password_lock: boolean}` (programs can change the style while they
      run, as vim does in insert mode; `password_lock` shows a lock in
      place of the cursor while a program reads a password)
    * `:window` - `%{padding: px, columns: n, rows: n, opacity: 0.1..1.0,
      start: :normal | :maximized | :fullscreen}`; `columns` and `rows`
      are the size of a new window, `opacity` the background's (it needs a
      compositor, and applies to windows opened after a change), `start`
      how a new window first shows
    * `:shell` - `%{command: path | nil, args: [binary]}`; nil runs your
      login shell
    * `:working_directory` - `:inherit` (a new tab starts where the active
      tab's shell is), `:home`, or a path
    * `:copy_on_select` - `true` (the primary selection), `:clipboard` (the
      clipboard too) or `false`
    * `:wheel_lines` - rows the mouse wheel scrolls per step
    * `:attention_after` - seconds a command must run for its end to ask
      for attention, when you're in another window (shells that mark
      their commands, OSC 133); nil never asks
    * `:bold_is_bright` - bold text in the 8 basic colors uses the bright ones
    * `:tab_bar` - `:bottom` (the default) or `:top`
    * `:title_bar` - guiltty's own title bar: `:compact` (the default, one
      text row tall), `:large` (two rows tall, bigger logo and round
      buttons) or `:none` (no bar: for tiling desktops like niri, which
      move windows with keys)
    * `:tab_style` - how the tabs look: `:powerline` (the default), `:flat`,
      `:rounded`, `:minimal` or `:separators`; their colors can be set in
      the theme (`tab_bar`, `tab_text`, `tab_active`, `tab_active_text`,
      `tab_accent`)
    * `:pane_border` - the line between split panes: `style:` `:solid`
      (the default), `:dashed`, `:double` or `:none`, and `thickness:`
      `:thin` (the default) or `:thick`; its colors can be set in the theme
      (`pane_border`, `pane_border_active`). With `dim_inactive:` `true`
      (the default), the panes without the focus have their text dimmed
    * `:ligatures` - join `->`, `!=`, `|>` and the like into one symbol,
      when the font has ligatures (JetBrains Mono, Fira Code)
    * `:broadcast_programs` - what a tab must be running to join the
      broadcast group (Ctrl+Shift+B): `["ssh", "mosh-client"]`
    * `:renderer` - `:vulkan` or `:gl`, for windows opened after a change;
      Vulkan falls back to OpenGL by itself when it can't start
    * `:ai` - `%{command: binary | nil, position: :right | :down | :tab,
      lock: boolean}`: the AI tool the `ai` key opens, beside you or in a
      tab of its own. nil opens nothing: guiltty doesn't pick one for you.
      With `lock` (the default), its tab is locked while the tool runs, so
      closing the window doesn't end it (`Guiltty.Tabs`, "Held tabs")
    * `:exec` - `[%{keys: [key], command: binary, position: atom}]`: your
      own keys, each running a program `:right` or `:down` of the focused
      pane, in a `:tab`, in a `:window` of its own, or in the
      `:background` with no terminal (`Guiltty.Exec`). In the file, each
      is a map (or keyword list) with `key:` (a name or a list of them),
      `command:` and `position:` (`:right` by default). A key one of
      guiltty's own keys already uses is an error, never a silent winner
    * `:clipboard_write` - programs can put text on the clipboard (OSC 52),
      from the focused pane; they can never read it
    * `:link_url` - Ctrl+click opens URLs found in plain text (http, https,
      mailto, file), not only links a program marked (OSC 8)
    * `:screen_reports` - answer DECRQCRA and the title reports, for test
      suites. Off: they let a program read the screen, even over ssh. For
      tabs opened after a change
    * `:visualizer` - bars in the tab bar that move with the music your
      speakers play (PipeWire), `Guiltty.Audio`. On by default; `false`
      stops recording the sound output, and the redraws of the bar (30
      a second while something plays)
  """

  use GenServer

  require Logger

  alias Guiltty.{Keymap, Theme}

  @poll_ms 1_000

  @default_keys %{
    new_window: ["ctrl+shift+n"],
    new_tab: ["ctrl+shift+t"],
    close_tab: ["ctrl+shift+w"],
    next_tab: ["ctrl+page_down", "ctrl+tab"],
    prev_tab: ["ctrl+page_up", "ctrl+shift+tab"],
    move_tab_left: ["ctrl+shift+page_up"],
    move_tab_right: ["ctrl+shift+page_down"],
    rename_tab: ["ctrl+shift+r"],
    scroll_page_up: ["shift+page_up"],
    scroll_page_down: ["shift+page_down"],
    scroll_top: ["shift+home"],
    scroll_bottom: ["shift+end"],
    clear_scrollback: ["ctrl+shift+k"],
    search: ["ctrl+shift+f"],
    prev_prompt: ["ctrl+shift+z"],
    next_prompt: ["ctrl+shift+x"],
    copy: ["ctrl+shift+c"],
    copy_output: ["ctrl+shift+g"],
    # J for jump: Ctrl+Shift+O (Kitty's and Alacritty's) splits here.
    hints: ["ctrl+shift+j"],
    select_all: ["ctrl+shift+a"],
    # Ctrl and the + key on US layouts (= and Shift+=) and on those where
    # + has a key of its own (Latin American, Spanish, German).
    zoom_in: ["ctrl+=", "ctrl+shift+=", "ctrl+plus"],
    zoom_out: ["ctrl+-"],
    zoom_reset: ["ctrl+0"],
    open_config: ["ctrl+,"],
    # H for help, a letter on every layout; Ctrl+Shift+/ (Ctrl+?) on US.
    cheatsheet: ["ctrl+shift+h", "ctrl+shift+/"],
    lock_tab: ["ctrl+shift+l"],
    broadcast: ["ctrl+shift+b"],
    # Super+Shift+F23 is what the AI key on newer laptops sends: the
    # keyboard presses those three keys for you.
    ai: ["ctrl+shift+space", "super+shift+f23"],
    split_right: ["ctrl+shift+o"],
    split_down: ["ctrl+shift+e"],
    # Ghostty's key for it. Ctrl+Shift+Z (tmux's prefix z) is prev_prompt.
    zoom_pane: ["ctrl+shift+enter"],
    # I for input.
    read_only: ["ctrl+shift+i"],
    fullscreen: ["f11"],
    focus_left: ["ctrl+shift+left"],
    focus_right: ["ctrl+shift+right"],
    focus_up: ["ctrl+shift+up"],
    focus_down: ["ctrl+shift+down"],
    resize_left: ["alt+shift+left"],
    resize_right: ["alt+shift+right"],
    resize_up: ["alt+shift+up"],
    resize_down: ["alt+shift+down"]
  }

  @max_scrollback 1_000_000
  @tab_styles [:flat, :powerline, :rounded, :minimal, :separators]

  def start_link(opts) do
    case Keyword.get(opts, :name, __MODULE__) do
      nil -> GenServer.start_link(__MODULE__, opts)
      name -> GenServer.start_link(__MODULE__, opts, name: name)
    end
  end

  @doc "The defaults, used for anything the file doesn't set."
  def defaults do
    %{
      theme: Theme.default(),
      font: %{family: "monospace", size: 14},
      keys: @default_keys,
      scrollback: 10_000,
      cursor: %{style: :block, blink: false, password_lock: true},
      window: %{padding: 6, columns: 80, rows: 24, opacity: 1.0, start: :normal},
      shell: %{command: nil, args: []},
      working_directory: :inherit,
      copy_on_select: true,
      wheel_lines: 3,
      attention_after: 10,
      bold_is_bright: true,
      tab_bar: :bottom,
      title_bar: :compact,
      pane_border: %{style: :solid, thickness: :thin, dim_inactive: true},
      tab_style: :powerline,
      ligatures: true,
      broadcast_programs: ["ssh", "mosh-client"],
      renderer: :vulkan,
      ai: %{command: nil, position: :right, lock: true},
      exec: [],
      clipboard_write: true,
      link_url: true,
      screen_reports: false,
      visualizer: true
    }
  end

  @doc "The current config (the defaults if guiltty's config process isn't running)."
  def get do
    if Process.whereis(__MODULE__), do: GenServer.call(__MODULE__, :get), else: defaults()
  end

  @doc """
  Sends `{:config, config}` to `pid` on every change, and
  `{:config_error, message}` while the file has an error (right away, if
  it has one now).
  """
  def subscribe(pid), do: GenServer.call(__MODULE__, {:subscribe, pid})

  @doc "The tab styles `tab_style` takes."
  def tab_styles, do: @tab_styles

  @doc """
  Sets one setting for every window, over the file's, until the file
  changes (then the file's value is back). `guiltty theme --set` uses it:
  trying a theme shouldn't rewrite your config. The value isn't checked
  here: the caller gives one already valid (`Guiltty.Theme.named/1`).
  """
  def override(key, value), do: GenServer.call(__MODULE__, {:override, key, value})

  def path, do: System.get_env("GUILTTY_CONFIG") || Path.expand("~/.config/guiltty/config.exs")

  @impl true
  def init(opts) do
    path = Keyword.get(opts, :path, path())
    state = %{path: path, mtime: nil, config: defaults(), subscribers: MapSet.new(), error: nil}
    {:ok, reload(state), {:continue, :poll}}
  end

  @impl true
  def handle_continue(:poll, state) do
    Process.send_after(self(), :poll, @poll_ms)
    {:noreply, state}
  end

  @impl true
  def handle_call(:get, _from, state), do: {:reply, state.config, state}

  def handle_call({:subscribe, pid}, _from, state) do
    Process.monitor(pid)
    if state.error, do: send(pid, {:config_error, state.error})
    {:reply, :ok, %{state | subscribers: MapSet.put(state.subscribers, pid)}}
  end

  def handle_call({:override, key, value}, _from, state) when is_map_key(state.config, key) do
    config = Map.put(state.config, key, value)
    Enum.each(state.subscribers, &send(&1, {:config, config}))
    # A window takes a new config as "the file loaded": a broken file must
    # still say so.
    if state.error, do: Enum.each(state.subscribers, &send(&1, {:config_error, state.error}))
    {:reply, :ok, %{state | config: config}}
  end

  @impl true
  def handle_info(:poll, state) do
    Process.send_after(self(), :poll, @poll_ms)
    {:noreply, if(mtime(state.path) != state.mtime, do: reload(state), else: state)}
  end

  def handle_info({:DOWN, _ref, :process, pid, _reason}, state) do
    {:noreply, %{state | subscribers: MapSet.delete(state.subscribers, pid)}}
  end

  defp reload(state) do
    mtime = mtime(state.path)

    case mtime && load(state.path) do
      nil ->
        %{state | mtime: mtime}

      {:ok, config} ->
        Logger.info("config: loaded #{state.path}")
        Enum.each(state.subscribers, &send(&1, {:config, config}))
        %{state | mtime: mtime, config: config, error: nil}

      {:error, reason} ->
        Logger.error("config: #{state.path} not applied: #{reason}")
        error = short_error(state.path, reason)
        Enum.each(state.subscribers, &send(&1, {:config_error, error}))
        %{state | mtime: mtime, error: error}
    end
  end

  # One line for the window: "config.exs:4: what's wrong". Errors with a
  # place in the file already start with "path:line:"; the others get the
  # file's name in front.
  defp short_error(path, reason) do
    first = reason |> String.split("\n", trim: true) |> List.first("") |> String.trim()
    name = Path.basename(path)

    if String.starts_with?(first, path),
      do: String.replace_prefix(first, path, name),
      else: "#{name}: #{first}"
  end

  defp mtime(path) do
    case File.stat(path, time: :posix) do
      {:ok, %{mtime: mtime}} -> mtime
      _ -> nil
    end
  end

  @doc false
  # Evaluates a config file and merges it over the defaults.
  def load(path) do
    # Monitored, not linked: whatever the file does, this process survives.
    parent = self()
    tag = make_ref()

    {pid, ref} =
      spawn_monitor(fn ->
        result =
          try do
            {:ok, path |> Code.eval_file() |> elem(0)}
          rescue
            e -> {:raised, e, __STACKTRACE__}
          end

        send(parent, {tag, result})
      end)

    receive do
      {^tag, {:ok, settings}} ->
        Process.demonitor(ref, [:flush])

        if Keyword.keyword?(settings),
          do: build(settings),
          else: {:error, "expected a keyword list, got #{inspect(settings, limit: 5)}"}

      {^tag, {:raised, e, stacktrace}} ->
        Process.demonitor(ref, [:flush])
        {:error, describe(e, stacktrace, path)}

      {:DOWN, ^ref, :process, ^pid, reason} ->
        {:error, Exception.format_exit(reason)}
    after
      5_000 ->
        Process.exit(pid, :kill)
        {:error, "took more than 5 seconds to evaluate"}
    end
  end

  # "path:line: message", with the line the problem is on: syntax errors
  # carry it, runtime errors have it in the stacktrace.
  defp describe(e, stacktrace, path) do
    message = e |> Exception.message() |> String.split("\n", trim: true) |> List.first("")
    message = Map.get(e, :description) || message

    line =
      Map.get(e, :line) ||
        Enum.find_value(stacktrace, fn {_m, _f, _a, info} ->
          # Stacktraces name files relative to the current directory.
          if info[:file] && Path.expand(to_string(info[:file])) == Path.expand(path),
            do: info[:line]
        end)

    if line, do: "#{path}:#{line}: #{message}", else: "#{path}: #{message}"
  end

  # The names each section accepts. A name that isn't here is almost always
  # a typo, which would otherwise be ignored without a word.
  defp known_names(d) do
    %{
      nil => Map.keys(d),
      font: Map.keys(d.font),
      theme: [:name, :fg, :bg, :cursor, :ansi] ++ Theme.tab_colors() ++ Theme.pane_colors(),
      pane_border: Map.keys(d.pane_border),
      cursor: Map.keys(d.cursor),
      window: Map.keys(d.window),
      shell: Map.keys(d.shell),
      keys: Map.keys(d.keys)
    }
  end

  # Every name in the file must be one guiltty knows, in every section
  # that's a keyword list.
  defp check_names(settings, d) do
    known = known_names(d)

    sections =
      [{nil, settings}] ++
        for {section, opts} <- settings,
            Map.has_key?(known, section),
            Keyword.keyword?(opts),
            do: {section, opts}

    Enum.find_value(sections, :ok, fn {section, opts} ->
      case Enum.find(Keyword.keys(opts), &(&1 not in known[section])) do
        nil -> nil
        name -> {:error, unknown_name(section, name, known[section])}
      end
    end)
  end

  defp unknown_name(section, name, known) do
    where = if section, do: "#{section}: unknown name", else: "unknown setting"

    suggestion =
      known
      |> Enum.map(&{&1, String.jaro_distance(to_string(&1), to_string(name))})
      |> Enum.max_by(&elem(&1, 1), fn -> {nil, 0} end)

    case suggestion do
      {best, score} when score >= 0.8 ->
        "#{where} #{inspect(name)} (did you mean #{inspect(best)}?)"

      _ ->
        "#{where} #{inspect(name)}"
    end
  end

  # A value of an unexpected shape (font: :big) can make a check raise.
  # That must be a message, never a crash of this process: it would take
  # the config down with it.
  defp build(settings) do
    with :ok <- check_names(settings, defaults()), do: build_checked(settings)
  rescue
    e -> {:error, "unexpected value: #{Exception.message(e) |> String.split("\n") |> hd()}"}
  end

  defp build_checked(settings) do
    d = defaults()
    get = &Keyword.get(settings, &1, &2)

    with {:ok, theme} <- theme(get.(:theme, []), d.theme),
         {:ok, font} <- font(get.(:font, []), d.font),
         {:ok, keys} <- keys(get.(:keys, []), d.keys),
         {:ok, scrollback} <- scrollback(get.(:scrollback, d.scrollback)),
         {:ok, cursor} <- cursor(get.(:cursor, []), d.cursor),
         {:ok, window} <- window(get.(:window, []), d.window),
         {:ok, shell} <- shell(get.(:shell, []), d.shell),
         {:ok, dir} <- working_directory(get.(:working_directory, d.working_directory)),
         {:ok, copy} <-
           one_of(:copy_on_select, get.(:copy_on_select, true), [true, false, :clipboard]),
         {:ok, wheel} <- number(:wheel_lines, get.(:wheel_lines, d.wheel_lines), 1..50),
         {:ok, attention} <- attention_after(get.(:attention_after, d.attention_after)),
         {:ok, bright} <- one_of(:bold_is_bright, get.(:bold_is_bright, true), [true, false]),
         {:ok, tab_bar} <- one_of(:tab_bar, get.(:tab_bar, d.tab_bar), [:top, :bottom]),
         {:ok, title_bar} <-
           one_of(:title_bar, get.(:title_bar, d.title_bar), [:compact, :large, :none]),
         {:ok, tab_style} <- one_of(:tab_style, get.(:tab_style, d.tab_style), @tab_styles),
         {:ok, ligatures} <- one_of(:ligatures, get.(:ligatures, d.ligatures), [true, false]),
         {:ok, pane_border} <- pane_border(get.(:pane_border, []), d.pane_border),
         {:ok, programs} <- programs(get.(:broadcast_programs, d.broadcast_programs)),
         {:ok, renderer} <- one_of(:renderer, get.(:renderer, d.renderer), [:vulkan, :gl]),
         {:ok, ai} <- ai(get.(:ai, []), d.ai),
         {:ok, exec} <- exec(get.(:exec, d.exec), keys),
         {:ok, clipboard_write} <-
           one_of(:clipboard_write, get.(:clipboard_write, d.clipboard_write), [true, false]),
         {:ok, link_url} <- one_of(:link_url, get.(:link_url, d.link_url), [true, false]),
         {:ok, screen_reports} <-
           one_of(:screen_reports, get.(:screen_reports, d.screen_reports), [true, false]),
         {:ok, visualizer} <-
           one_of(:visualizer, get.(:visualizer, d.visualizer), [true, false]) do
      {:ok,
       %{
         theme: theme,
         font: font,
         keys: keys,
         scrollback: scrollback,
         cursor: cursor,
         window: window,
         shell: shell,
         working_directory: dir,
         copy_on_select: copy,
         wheel_lines: wheel,
         attention_after: attention,
         bold_is_bright: bright,
         tab_bar: tab_bar,
         title_bar: title_bar,
         tab_style: tab_style,
         ligatures: ligatures,
         pane_border: pane_border,
         broadcast_programs: programs,
         renderer: renderer,
         ai: ai,
         exec: exec,
         clipboard_write: clipboard_write,
         link_url: link_url,
         screen_reports: screen_reports,
         visualizer: visualizer
       }}
    end
  end

  @pane_styles [:solid, :dashed, :double, :none]

  defp pane_border(opts, d) when is_list(opts) do
    with {:ok, style} <-
           one_of(:"pane_border style", Keyword.get(opts, :style, d.style), @pane_styles),
         {:ok, thickness} <-
           one_of(:"pane_border thickness", Keyword.get(opts, :thickness, d.thickness), [
             :thin,
             :thick
           ]),
         {:ok, dim} <-
           one_of(
             :"pane_border dim_inactive",
             Keyword.get(opts, :dim_inactive, d.dim_inactive),
             [true, false]
           ) do
      {:ok, %{style: style, thickness: thickness, dim_inactive: dim}}
    end
  end

  defp pane_border(_other, _d),
    do: {:error, "pane_border: expected a keyword list, like [style: :solid, thickness: :thin]"}

  defp cursor(opts, d) when is_list(opts) do
    with {:ok, style} <-
           one_of(:"cursor style", Keyword.get(opts, :style, d.style), [:block, :bar, :underline]),
         {:ok, blink} <-
           one_of(:"cursor blink", Keyword.get(opts, :blink, d.blink), [true, false]),
         {:ok, lock} <-
           one_of(
             :"cursor password_lock",
             Keyword.get(opts, :password_lock, d.password_lock),
             [true, false]
           ) do
      {:ok, %{style: style, blink: blink, password_lock: lock}}
    end
  end

  defp cursor(_, _), do: {:error, "cursor: expected a keyword list"}

  defp window(opts, d) when is_list(opts) do
    opacity = Keyword.get(opts, :opacity, d.opacity)

    with {:ok, padding} <-
           number(:"window padding", Keyword.get(opts, :padding, d.padding), 0..100),
         {:ok, columns} <-
           number(:"window columns", Keyword.get(opts, :columns, d.columns), 10..1000),
         {:ok, rows} <- number(:"window rows", Keyword.get(opts, :rows, d.rows), 3..1000),
         {:ok, start} <-
           one_of(:"window start", Keyword.get(opts, :start, d.start), [
             :normal,
             :maximized,
             :fullscreen
           ]),
         true <- is_number(opacity) and opacity >= 0.1 and opacity <= 1.0 do
      {:ok, %{padding: padding, columns: columns, rows: rows, opacity: opacity / 1, start: start}}
    else
      false -> {:error, "window opacity: expected a number from 0.1 to 1.0"}
      error -> error
    end
  end

  defp window(_, _), do: {:error, "window: expected a keyword list"}

  defp shell(opts, d) when is_list(opts) do
    command = Keyword.get(opts, :command, d.command)
    args = Keyword.get(opts, :args, d.args)

    if (command == nil or (is_binary(command) and command != "")) and is_list(args) and
         Enum.all?(args, &is_binary/1),
       do: {:ok, %{command: command, args: args}},
       else: {:error, "shell: expected command: \"/path\" and args: [strings]"}
  end

  defp shell(_, _), do: {:error, "shell: expected a keyword list"}

  defp ai(opts, d) when is_list(opts) do
    command = Keyword.get(opts, :command, d.command)

    with true <- Keyword.keyword?(opts),
         true <- command == nil or (is_binary(command) and String.trim(command) != ""),
         true <- is_boolean(Keyword.get(opts, :lock, d.lock)),
         {:ok, position} <-
           one_of(:"ai position", Keyword.get(opts, :position, d.position), [:right, :down, :tab]) do
      {:ok, %{command: command, position: position, lock: Keyword.get(opts, :lock, d.lock)}}
    else
      {:error, _} = error ->
        error

      false ->
        {:error,
         "ai: expected command: \"a program\", position: :right, :down or :tab, and lock: true or false"}
    end
  end

  defp ai(_, _), do: {:error, "ai: expected a keyword list"}

  @exec_fields [:key, :command, :position]
  @exec_positions [:right, :down, :tab, :window, :background]

  # Each entry is checked on its own, and claims its keys: a key that
  # guiltty or an earlier entry already has is an error. Bindings are
  # tried in order, so a key bound twice would only ever run the first.
  defp exec(entries, keys) when is_list(entries) do
    entries
    |> Enum.with_index(1)
    |> Enum.reduce_while({[], taken_keys(keys)}, fn {entry, n}, {done, taken} ->
      case exec_entry(entry, "exec #{n}", taken) do
        {:ok, checked, taken} -> {:cont, {[checked | done], taken}}
        {:error, _} = error -> {:halt, error}
      end
    end)
    |> case do
      {:error, _} = error -> error
      {done, _taken} -> {:ok, Enum.reverse(done)}
    end
  end

  defp exec(_, _),
    do: {:error, ~s(exec: expected a list, like [%{key: "ctrl+shift+m", command: "btop"}])}

  defp exec_entry(entry, where, taken) do
    with {:ok, entry} <- exec_map(entry, where),
         :ok <- exec_fields(entry, where),
         {:ok, names} <- exec_keys(Map.get(entry, :key), where),
         {:ok, command} <- exec_command(Map.get(entry, :command), where),
         {:ok, position} <-
           one_of(:"#{where} position", Map.get(entry, :position, :right), @exec_positions),
         {:ok, taken} <- claim(names, taken, where, command) do
      {:ok, %{keys: names, command: command, position: position}, taken}
    end
  end

  defp exec_map(entry, _where) when is_map(entry), do: {:ok, entry}

  defp exec_map(entry, where) when is_list(entry) do
    if Keyword.keyword?(entry), do: {:ok, Map.new(entry)}, else: exec_map(nil, where)
  end

  defp exec_map(_, where),
    do: {:error, ~s(#{where}: expected a map, like %{key: "ctrl+shift+m", command: "btop"})}

  defp exec_fields(entry, where) do
    case Enum.find(Map.keys(entry), &(&1 not in @exec_fields)) do
      nil -> :ok
      name -> {:error, unknown_name(where, name, @exec_fields)}
    end
  end

  defp exec_keys(name, where) when is_binary(name), do: exec_keys([name], where)

  defp exec_keys([_ | _] = names, where) do
    if Enum.all?(names, &is_binary/1),
      do: {:ok, names},
      else: exec_keys(nil, where)
  end

  defp exec_keys(_, where),
    do: {:error, ~s(#{where} key: expected a key name, like "ctrl+shift+m", or a list of them)}

  defp exec_command(command, where) do
    if is_binary(command) and String.trim(command) != "",
      do: {:ok, command},
      else: {:error, ~s(#{where} command: expected a program, like "btop")}
  end

  defp claim(names, taken, where, command) do
    Enum.reduce_while(names, {:ok, taken}, fn name, {:ok, taken} ->
      case Keymap.parse_key(name) do
        :error ->
          {:halt, {:error, "#{where} key: unknown key name #{inspect(name)}"}}

        {:ok, binding} when is_map_key(taken, binding) ->
          {:halt, {:error, "#{where} key: #{name} is already #{Map.fetch!(taken, binding)}"}}

        {:ok, binding} ->
          {:cont, {:ok, Map.put(taken, binding, "used by #{inspect(command)}")}}
      end
    end)
  end

  # The keys guiltty already answers: the `keys` setting, Ctrl+Shift+1-9
  # (go to a tab), and the paste keys, which the renderer handles itself
  # before any binding could see them.
  defp taken_keys(keys) do
    fixed = [
      {"go to a tab", for(n <- 1..9, do: "ctrl+shift+#{n}")},
      {"paste", ["ctrl+shift+v", "shift+insert"]}
    ]

    for {action, names} <- Map.to_list(keys) ++ fixed,
        name <- names,
        {:ok, binding} <- [Keymap.parse_key(name)],
        into: %{},
        do: {binding, "#{action}"}
  end

  defp working_directory(dir) when dir in [:inherit, :home], do: {:ok, dir}
  defp working_directory("/" <> _ = dir), do: {:ok, dir}
  defp working_directory("~" <> _ = dir), do: {:ok, Path.expand(dir)}

  defp working_directory(other),
    do: {:error, "working_directory: expected :inherit, :home or a path, got #{inspect(other)}"}

  # Program names as /proc shows them (at most 15 characters: comm(5)).
  defp programs([_ | _] = names) do
    if Enum.all?(names, &(is_binary(&1) and &1 != "")),
      do: {:ok, names},
      else: {:error, "broadcast_programs: expected program names, like [\"ssh\"]"}
  end

  defp programs(_), do: {:error, "broadcast_programs: expected a list of program names"}

  defp one_of(name, value, allowed) do
    if value in allowed,
      do: {:ok, value},
      else: {:error, "#{name}: expected one of #{inspect(allowed)}, got #{inspect(value)}"}
  end

  defp number(_name, n, range) when is_integer(n) and n >= range.first and n <= range.last,
    do: {:ok, n}

  defp number(name, n, range),
    do:
      {:error,
       "#{name}: expected a number from #{range.first} to #{range.last}, got #{inspect(n)}"}

  defp attention_after(nil), do: {:ok, nil}
  defp attention_after(n) when is_integer(n) and n in 0..86_400, do: {:ok, n}

  defp attention_after(n),
    do: {:error, "attention_after: expected seconds from 0 to 86400, or nil, got #{inspect(n)}"}

  defp scrollback(n) when is_integer(n) and n in 0..@max_scrollback, do: {:ok, n}

  defp scrollback(_),
    do: {:error, "scrollback: expected a number of rows from 0 to #{@max_scrollback}"}

  # A theme is a name ("dracula"), or a keyword list of colors, which may
  # start from a named theme with `name:`.
  defp theme(name, _default) when is_binary(name), do: theme([name: name], nil)

  defp theme(opts, default) when is_list(opts) do
    case Keyword.get(opts, :name) do
      nil -> colors(opts, default)
      name -> with {:ok, base} <- named_theme(name), do: colors(opts, base)
    end
  end

  defp theme(other, _default),
    do: {:error, "theme: expected a name or a keyword list, got #{inspect(other)}"}

  defp named_theme(name) do
    case Theme.named(name) do
      {:ok, theme} ->
        {:ok, theme}

      :error ->
        {:error,
         "theme: unknown name #{inspect(name)}, try one of #{Enum.join(Theme.names(), ", ")}"}
    end
  end

  defp colors(opts, default) do
    with {:ok, fg} <- color(opts[:fg], default.fg),
         {:ok, bg} <- color(opts[:bg], default.bg),
         {:ok, cursor} <- color(opts[:cursor], default.cursor),
         {:ok, ansi} <- ansi(opts[:ansi], default.ansi),
         {:ok, tab} <- tab_colors(opts, default) do
      {:ok, struct(%Theme{fg: fg, bg: bg, cursor: cursor, ansi: ansi}, tab)}
    end
  end

  # Each one nil (derived by the renderer) unless set, here or in the
  # theme this one starts from.
  defp tab_colors(opts, default) do
    Enum.reduce_while(Theme.tab_colors() ++ Theme.pane_colors(), {:ok, []}, fn name, {:ok, acc} ->
      case color(opts[name], Map.get(default, name)) do
        {:ok, rgb} -> {:cont, {:ok, [{name, rgb} | acc]}}
        {:error, why} -> {:halt, {:error, "theme #{name}: #{why}"}}
      end
    end)
  end

  defp ansi(nil, default), do: {:ok, default}

  defp ansi(list, _default) when is_list(list) and length(list) == 16 do
    Enum.reduce_while(list, {:ok, []}, fn hex, {:ok, acc} ->
      case color(hex, nil) do
        {:ok, rgb} -> {:cont, {:ok, acc ++ [rgb]}}
        error -> {:halt, error}
      end
    end)
  end

  defp ansi(_other, _default), do: {:error, "theme ansi: expected 16 colors"}

  defp color(nil, default), do: {:ok, default}

  defp color("#" <> <<r::binary-size(2), g::binary-size(2), b::binary-size(2)>> = hex, _default) do
    with {r, ""} <- Integer.parse(r, 16),
         {g, ""} <- Integer.parse(g, 16),
         {b, ""} <- Integer.parse(b, 16) do
      {:ok, {r, g, b}}
    else
      _ -> {:error, "bad color #{hex}"}
    end
  end

  defp color(other, _default), do: {:error, "bad color #{inspect(other)}, expected \"#rrggbb\""}

  defp font(opts, _default) when not is_list(opts),
    do: {:error, "font: expected a keyword list, like [family: \"monospace\", size: 14]"}

  defp font(opts, default) do
    family = Keyword.get(opts, :family, default.family)
    size = Keyword.get(opts, :size, default.size)

    if is_binary(family) and family != "" and is_integer(size) and size in 6..96,
      do: {:ok, %{family: family, size: size}},
      else: {:error, "font: expected a family name and a size from 6 to 96"}
  end

  defp keys(opts, _defaults) when not is_list(opts),
    do: {:error, "keys: expected a keyword list, like [new_tab: [\"ctrl+shift+t\"]]"}

  defp keys(opts, defaults) do
    merged = Map.merge(defaults, Map.new(opts))

    case Enum.find(merged, fn {_action, keys} ->
           not (is_list(keys) and Enum.all?(keys, &is_binary/1))
         end) do
      nil -> {:ok, merged}
      {action, _} -> {:error, "keys #{action}: expected a list of strings"}
    end
  end
end
