#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Baldur hardware observations and sanitized diagnostic export.

read_service() {
  /usr/sbin/ioreg -a -r -d 1 -n "$1"
}

read_wifi_ps() {
  /usr/sbin/sysctl -n machdep.sm8750_wifi_ps
}

uptime_ms() {
  # The driver timestamps are based on mach_absolute_time.
  /usr/bin/perl -T -MTime::HiRes=CLOCK_UPTIME_RAW,clock_gettime -e '
    my $seconds = clock_gettime(CLOCK_UPTIME_RAW);
    exit 1 unless defined($seconds) && $seconds >= 0;
    printf "%.0f\n", int($seconds * 1000);
  '
}

normalize_uptime_ms() (
  set -o pipefail
  local value
  uptime_ms | {
    if IFS= read -r -d '' value; then
      exit 1
    fi
    value="${value%$'\n'}"
    [[ "$value" =~ ^(0|[1-9][0-9]{0,15})$ ]] || exit 1
    printf '%s' "$value"
  }
)

validated_plist() {
  /usr/bin/perl -T -MXML::Parser -e '
    use strict;
    use warnings;
    binmode STDIN;
    binmode STDOUT;
    local $/;
    my $xml = <STDIN>;
    exit 0 unless defined $xml;

    my @elements;
    my %value_tag = map { $_ => 1 } qw(array dict string integer real data date true false);
    # Use an empty external subset so no DTD is loaded and unknown entities fail.
    my $parser = XML::Parser->new(ParseParamEnt => 1, Handlers => {
      Doctype => sub {
        my ($expat, $name, $system, $public, $internal) = @_;
        die unless $name eq "plist" && !$internal;
        die if defined($system) && $system ne "http://www.apple.com/DTDs/PropertyList-1.0.dtd";
        die if defined($public) && $public !~ /\A-\/\/Apple(?: Computer)?\/\/DTD PLIST 1\.0\/\/EN\z/;
      },
      ExternEnt => sub { return "" },
      Start => sub {
        my ($expat, $tag, %attributes) = @_;
        my $parent = $elements[-1];
        if (!$parent) {
          die unless $tag eq "plist";
          die if exists($attributes{version}) && delete($attributes{version}) ne "1.0";
        } elsif ($parent->{tag} eq "plist") {
          die unless $value_tag{$tag} && ++$parent->{children} == 1;
        } elsif ($parent->{tag} eq "array") {
          die unless $value_tag{$tag};
        } elsif ($parent->{tag} eq "dict") {
          my $expect_key = $parent->{children}++ % 2 == 0;
          die unless $expect_key ? $tag eq "key" : $value_tag{$tag};
        } else {
          die;
        }
        die if %attributes;
        push @elements, { tag => $tag, children => 0, text => "" };
      },
      Char => sub {
        my ($expat, $text) = @_;
        my $element = $elements[-1] or return;
        my $tag = $element->{tag};
        $element->{text} .= $text if $tag eq "key";
        die if $tag =~ /\A(?:plist|array|dict)\z/ && $text =~ /[^ \t\n\r]/;
        die if $tag eq "true" || $tag eq "false";
      },
      End => sub {
        my ($expat, $tag) = @_;
        my $element = pop @elements;
        die if $tag eq "plist" && $element->{children} != 1;
        die if $tag eq "dict" && $element->{children} % 2;
        die if $tag eq "key" && $elements[-1]{keys}{$element->{text}}++;
      },
    });
    exit 0 unless eval { $parser->parse($xml); 1 };
    print $xml or exit 1;
  '
}

normalize_service() {
  local service="$1" snapshot clock=unknown
  # Read through EOF without stripping newlines or silently discarding NULs.
  if IFS= read -r -d '' snapshot; then
    return 1
  fi
  if [ "$service" = BaldurPower ] && [ -n "$snapshot" ]; then
    clock="$(normalize_uptime_ms 2>/dev/null)" || clock=unknown
  fi

  {
    if [ -n "$snapshot" ]; then
      printf '%s' "$snapshot" | validated_plist
    fi
  } | /usr/bin/osascript -l JavaScript -e '
    ObjC.import("Foundation");
    ObjC.import("CoreFoundation");

    function run(args) {
      const data = $.NSFileHandle.fileHandleWithStandardInput.readDataToEndOfFile;
      const format = Ref();
      const plist = $.NSPropertyListSerialization.propertyListWithDataOptionsFormatError(
        data, 0, format, null);
      let entry = null;
      if (!plist.isNil() && format[0] === $.NSPropertyListXMLFormat_v1_0 &&
          plist.isKindOfClass($.NSArray) && Number(plist.count) === 1) {
        const item = plist.objectAtIndex(0);
        if (item.isKindOfClass($.NSDictionary)) entry = item;
      }

      const lines = [];
      function emit(key, value) {
        lines.push(key + "=" + (value === null ? "unknown" : value));
      }
      function get(key) {
        const value = entry && entry.objectForKey(key);
        return value && !value.isNil() ? value : null;
      }
      function integer(key, min, max) {
        const value = get(key);
        if (value === null || $.CFGetTypeID(value) !== $.CFNumberGetTypeID() ||
            $.CFNumberIsFloatType(value)) return null;
        const number = Number(ObjC.unwrap(value.stringValue));
        return Number.isSafeInteger(number) && number >= min && number <= max
          ? number : null;
      }
      function bool(key) {
        const value = get(key);
        return value !== null && $.CFGetTypeID(value) === $.CFBooleanGetTypeID()
          ? value.boolValue : null;
      }
      function choice(key, choices) {
        const value = get(key);
        if (value === null || $.CFGetTypeID(value) !== $.CFStringGetTypeID()) return null;
        const text = ObjC.unwrap(value);
        return choices.indexOf(text) >= 0 ? text : null;
      }
      function bit(key, yes, no) {
        const value = integer(key, 0, 1);
        return value === null ? null : value === 1 ? yes : no;
      }

      switch (args[0]) {
        case "AGXAccelerator": {
          const up = integer("BaldurGpuUp", 0, 1);
          const live = up === 1;
          const gx = live ? bit("BaldurGpuGxOn", "on", "off") : null;
          const max = live ? integer("BaldurGpuMaxFreqMhz", 160, 1300) : null;
          const request = live ? integer("BaldurGpuFreqMhz", 160, max === null ? 1300 : max) : null;
          // The driver leaves this at zero if it cannot read the SMMU.
          const fsr = live ? integer("BaldurGpuCb0Fsr", 1, 0xffffffff) : null;
          emit("gpu.up", up);
          // The driver also reports zero when it cannot read the GMU.
          emit("gpu.gx_driver", gx);
          emit("gpu.ifpc", live ? bit("BaldurGpuIfpc", "enabled", "disabled") : null);
          emit("gpu.ifpc_residency_pct", live ? integer("BaldurGpuIfpcPct", 0, 100) : null);
          emit("gpu.busy_pct", live ? integer("BaldurGpuBusyPct", 0, 100) : null);
          emit("gpu.cached_request_mhz", request);
          emit("gpu.active_mhz", gx === "on" ? request : null);
          emit("gpu.cb0_fsr", fsr !== null && (fsr & ~0xc00001fe) === 0 ? fsr : null);
          emit("gpu.recoveries", live ? integer("BaldurGpuRecoveries", 0, 4294967295) : null);
          break;
        }
        case "BaldurPower": {
          const valid = bool("TelemetryValid");
          const refresh = integer("LastRefreshUptimeMS", 0, Number.MAX_SAFE_INTEGER);
          const sample = integer("LastValidSampleUptimeMS", 0, Number.MAX_SAFE_INTEGER);
          const now = Number(args[1]);
          let screen = null;
          if (valid === false) {
            screen = "failed";
          } else if (valid === true && refresh !== null && sample !== null &&
                     Number.isSafeInteger(now)) {
            screen = refresh === sample && now >= sample && now - sample <= 10000
              ? "passed" : "failed";
          }
          const passed = screen === "passed";
          const limit = passed ? integer("ChargeLimitPercent", 0, 100) : null;
          emit("power.telemetry_valid", valid);
          emit("power.timestamp_screen", screen);
          emit("power.external_online_observed", passed ? integer("ExternalOnline", 0, 1) : null);
          emit("power.charge_limit_pct", limit === 0 || limit >= 55 ? limit : null);
          emit("power.input_suspended", passed ? bool("InputSuspended") : null);
          break;
        }
        case "AppleSmartBattery": {
          const valid = bool("TelemetryValid");
          emit("apple.telemetry_valid", valid);
          emit("apple.raw_external_connected_observed", valid ? bool("AppleRawExternalConnected") : null);
          emit("apple.external_connected_policy", valid ? bool("ExternalConnected") : null);
          emit("apple.capacity_pct_observed", valid ? integer("CurrentCapacity", 0, 100) : null);
          emit("apple.cycles_observed", valid ? integer("CycleCount", 0, 2147483647) : null);
          // The Apple flag and the BaldurPower timestamps supply no shared generation.
          emit("apple.freshness", null);
          emit("combined.health", null);
          emit("combined.supply", null);
          emit("combined.battery", null);
          break;
        }
        case "BaldurPanel":
          emit("panel.asleep", bool("BaldurPanelAsleep"));
          emit("panel.sleeps", integer("BaldurPanelSleeps", 0, 4294967295));
          break;
        case "Sm8750Thermal":
          emit("thermal.throttle_state", choice("thermal-throttle-state", [
            "nominal", "guard-no-tsens", "skin-serious", "junction-serious",
            "skin-gear", "junction-throttle", "critical"
          ]));
          break;
        case "Sm8750Dp": {
          emit("dp.state", choice("BaldurDpState", [
            "idle", "survey-only", "unclocked", "unsupported-pin", "fsa4480-error",
            "clock-error", "qmp-error", "aux-error", "edid-error", "train-failed",
            "stream-failed", "dpu-panel-conflict", "aux-edid-ready", "streaming-tpg",
            "streaming-dpu", "pending"
          ]));
          const bpc = integer("BaldurDpActiveBpc", 0, 10);
          emit("dp.active_bpc", [0, 8, 10].indexOf(bpc) >= 0 ? bpc : null);
          break;
        }
      }
      return lines.join("\n");
    }
  ' "$service" "$clock"
}

collect_service() (
  set -o pipefail
  local fields
  if fields="$(read_service "$1" | normalize_service "$1")"; then
    printf '%s\n' "$fields"
  else
    normalize_service "$1" </dev/null
  fi
) 2>/dev/null

normalize_wifi_ps() (
  set -o pipefail
  local value
  read_wifi_ps | {
    if IFS= read -r -d '' value; then
      exit 1
    fi
    case "$value" in
      0|$'0\n') printf '0' ;;
      1|$'1\n') printf '1' ;;
      *) exit 1 ;;
    esac
  }
)

generate_report() {
  local service wifi
  for service in AGXAccelerator BaldurPower AppleSmartBattery BaldurPanel; do
    collect_service "$service" || return 1
  done
  wifi="$(normalize_wifi_ps)" || wifi=unknown
  printf 'wifi.ps_requested=%s\n' "$wifi"
  for service in Sm8750Thermal Sm8750Dp; do
    collect_service "$service" || return 1
  done
}

default_bundle_path() {
  local stamp
  stamp="$(/bin/date '+%Y%m%d-%H%M%S')" || return 1
  [[ "$stamp" =~ ^[0-9]{8}-[0-9]{6}$ ]] || return 1
  printf '/tmp/baldur-doctor-%s.tar.gz\n' "$stamp"
}

canonical_archive() (
  set -o pipefail
  unset GZIP
  # Write exactly one USTAR header, one payload, and two end-of-archive blocks.
  /usr/bin/perl -T -e '
    use strict;
    use warnings;
    binmode STDIN;
    binmode STDOUT;
    local $/;
    my $report = <STDIN>;
    exit 1 unless defined($report) && length($report) > 0;
    my $size = length($report);

    my $header = pack("a100 a8 a8 a8 a12 a12 a8 a1 a100 a6 a2 a32 a32 a8 a8 a155 a12",
        "report.txt", "0000600", "0000000", "0000000",
        sprintf("%011o", $size), "00000000000", " " x 8, "0", "",
        "ustar", "00", "", "", "0000000", "0000000", "", "");
    substr($header, 148, 8) = sprintf("%06o\0 ", unpack("%32C*", $header));
    print $header, $report, "\0" x ((512 - $size % 512) % 512 + 1024)
        or exit 1;
    close STDOUT or exit 1;
  ' | /usr/bin/gzip -n -c
)

create_archive() {
  canonical_archive < "$1" > "$2"
}

regular_archive() {
  /usr/bin/perl -T -MFcntl=:mode -e '
    my @info = lstat($ARGV[0]);
    exit(!(@info && S_ISREG($info[2]) && $info[3] == 1));
  ' -- "$1"
}

check_destination() {
  /usr/bin/perl -T -MErrno=ENOENT -MFcntl=:mode -e '
    my @info = lstat($ARGV[0]);
    exit(@info ? !(S_ISREG($info[2]) && $info[3] == 1) : $! != ENOENT);
  ' -- "$1"
}

publish_archive() {
  /usr/bin/perl -T -MErrno=ENOENT -MFcntl=:mode -e '
    my ($source, $dest) = map { /\A([^\0]+)\z/ ? $1 : exit 1 } @ARGV;
    my @source = lstat($source);
    exit 1 unless @source && S_ISREG($source[2]) && $source[3] == 1;
    my @dest = lstat($dest);
    exit 1 if @dest ? !(S_ISREG($dest[2]) && $dest[3] == 1) : $! != ENOENT;
    exit(!rename($source, $dest));
  ' -- "$1" "$2"
}

check_directory() {
  /usr/bin/perl -T -MCwd=getcwd -e '
    my $dir = $ARGV[0];
    $dir = getcwd() . "/" . $dir unless $dir =~ m{^/};
    my $current = "";
    for my $component (split m{/+}, $dir) {
        next if $component eq "" || $component eq ".";
        if ($component eq "..") {
            $current =~ s{/[^/]+\z}{};
            next;
        }
        $current .= "/" . $component;
        if (-l $current) {
            # Darwin provides these standard aliases for real system directories.
            my $target = readlink($current);
            exit 1 unless ($current eq "/tmp" || $current eq "/var") &&
                defined($target) && ($target eq "private$current" || $target eq "/private$current");
            $current = "/private$current";
        }
        exit 1 unless -d $current;
    }
  ' -- "$1"
}

bundle_report() (
  set -o pipefail
  umask 077
  unset CDPATH
  local destination="$1" report="$2" directory leaf staging
  case "$destination" in
    */*) directory="${destination%/*}"; leaf="${destination##*/}"; directory="${directory:-/}" ;;
    *) directory=.; leaf="$destination" ;;
  esac
  case "$leaf" in ''|.|..) return 1 ;; esac

  # Keep all subsequent relative operations rooted in the destination directory.
  check_directory "$directory" && cd -P -- "$directory" || return 1
  destination="./$leaf"
  check_destination "$destination" || return 1
  staging="$(/usr/bin/mktemp -d ./.baldur-doctor.XXXXXXXX)" || return 1
  trap '/bin/rm -rf -- "$staging"' EXIT
  trap 'exit 1' HUP INT TERM

  printf '%s\n' "$report" > "$staging/report.txt" &&
    create_archive "$staging/report.txt" "$staging/archive.tar.gz" &&
    regular_archive "$staging/archive.tar.gz" &&
    printf '%s\n' "$report" | canonical_archive | /usr/bin/cmp -s "$staging/archive.tar.gz" - &&
    publish_archive "$staging/archive.tar.gz" "$destination"
)

main() (
  export PATH="/usr/bin:/bin:/usr/sbin:/sbin"
  export LC_ALL=C
  local bundle_path report default_path=0
  case "${1-}" in
    '')
      if [ "$#" -eq 0 ]; then
        if ! report="$(generate_report 2>/dev/null)"; then
          printf 'Diagnostic report failed.\n' >&2
          return 1
        fi
        printf '%s\n' "$report"
        return 0
      fi
      ;;
    -h|--help)
      if [ "$#" -eq 1 ]; then
        printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n'
        return 0
      fi
      ;;
    --bundle)
      if [ "$#" -eq 1 ]; then
        default_path=1
        if ! bundle_path="$(default_bundle_path 2>/dev/null)"; then
          printf 'Diagnostic bundle failed.\n' >&2
          return 1
        fi
      elif [ "$#" -eq 2 ] && [ -n "$2" ] && [ "${2#-}" = "$2" ]; then
        bundle_path="$2"
      else
        printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
        return 2
      fi
      if ! report="$(generate_report 2>/dev/null)" ||
         ! bundle_report "$bundle_path" "$report" >/dev/null 2>&1; then
        printf 'Diagnostic bundle failed.\n' >&2
        return 1
      fi
      printf '%s\n' "$report"
      printf 'Sanitized diagnostic bundle saved.\n'
      if [ "$default_path" -eq 1 ] &&
         [[ "$bundle_path" =~ ^/tmp/baldur-doctor-[0-9]{8}-[0-9]{6}\.tar\.gz$ ]]; then
        printf 'Bundle path %s\n' "$bundle_path"
      fi
      return 0
      ;;
  esac
  printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
  return 2
)

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main "$@"
fi
