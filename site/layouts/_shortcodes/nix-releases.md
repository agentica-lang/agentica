{{- /* The entries of `releases` in the Nix flake of Getting started, from data/nix.json (tools/nix_hashes.py). */ -}}
{{- range $i, $r := hugo.Data.nix }}{{ if $i }}
{{ end }}        {{ $r.system }} = {
          version = "{{ $r.version }}";
          platform = "{{ $r.platform }}";
          hash = "{{ $r.hash }}";
        };{{ end -}}
