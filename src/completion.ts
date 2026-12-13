import { fail } from "./image"

// Bash splits words at a colon by default. Complete the whole drive path and
// trim off its prefix if readline already kept that part.
const scripts: Record<string, string> = {
  bash: `_sieffs_complete() {
 local word="$2" id="" part
 if (( COMP_CWORD == 1 )); then
   mapfile -t COMPREPLY < <(compgen -f -- "$word")
 elif (( COMP_CWORD == 2 )); then
   mapfile -t COMPREPLY < <(compgen -W '@commands@' -- "$word")
 else
   local -a words=("\${COMP_WORDS[@]}")
   if [[ "$3" == : ]]; then id="\${words[COMP_CWORD-2]}:"; fi
   if [[ "$word" == : ]]; then id="$3:"; word=""; fi
   COMPREPLY=()
   while IFS= read -r part; do
     COMPREPLY+=("\${part#"$id"}")
   done < <(sieffs --complete "\${words[1]}" "$id$word" "\${words[2]}" "$((COMP_CWORD-2))" 2>/dev/null)
   compopt -o filenames
 fi
}
complete -o default -F _sieffs_complete sieffs`,
  zsh: `#compdef sieffs
_sieffs() {
 if (( CURRENT == 2 )); then _files
 elif (( CURRENT == 3 )); then compadd @commands@
 else compadd -- "\${(@f)$(sieffs --complete "$words[2]" "$PREFIX" "$words[3]" "$((CURRENT-3))" 2>/dev/null)}" || _files
 fi
}
compdef _sieffs sieffs`,
  fish: `complete -c sieffs -n 'test (count (commandline -opc)) -eq 2' -fa '@commands@'
complete -c sieffs -n 'test (count (commandline -opc)) -gt 2' -a '(sieffs --complete (commandline -opc)[2] (commandline -ct) (commandline -opc)[3] (math (count (commandline -opc)) - 2) 2>/dev/null)'`,
}
export function completion(shell: string, commands: string[]) {
  if (!Object.hasOwn(scripts, shell)) fail("Usage: sieffs completion bash|zsh|fish")
  console.log(scripts[shell].replace("@commands@", commands.join(" ")))
}
