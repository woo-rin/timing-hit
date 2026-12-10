#!/usr/bin/env bash
# batting.log 를 분석해서 타격 기록을 요약한다.
# 사용법: ./stats.sh [batting.log]
LOG="${1:-batting.log}"
[ -f "$LOG" ] || { echo "로그 파일이 없어요: $LOG"; exit 1; }

echo "== 판정별 횟수 =="
grep -v '^#' "$LOG" | tail -n +2 | cut -d, -f6 | sort | uniq -c | sort -rn

echo
echo "== 구종별 평균 타이밍 (+ 늦음 / - 빠름) =="
grep -v '^#' "$LOG" | tail -n +2 | awk -F, '$5 != "" { s[$3]+=$5; n[$3]++ }
  END { for (k in s) printf "  %-8s %+6.1fms  (%d번 스윙)\n", k, s[k]/n[k], n[k] }'

echo
echo "== 전체 타이밍 경향 =="
grep -v '^#' "$LOG" | tail -n +2 | awk -F, '$5 != "" {
    d=$5; a=(d<0?-d:d); sum+=a; n++; if (d<0) early++; else late++
    if (best=="" || a<best) best=a }
  END { if (n==0) { print "  스윙 기록이 없어요"; exit }
        printf "  평균 오차 %.1fms, 빠름 %d번 / 늦음 %d번, 최고 기록 %.1fms\n", sum/n, early, late, best }'

echo
echo "== 선구안 (존 밖 공에 스윙한 비율) =="
grep -v '^#' "$LOG" | tail -n +2 | awk -F, '$8 == "out" { n++; if ($6 != "BALL") chase++ }
  $8 == "in" && $9 != "" { m+=$9; k++ }
  END { if (n) printf "  존 밖 공 %d개 중 %d번 스윙 (%.0f%%)\n", n, chase, chase*100/n; else print "  기록 없음"
        if (k) printf "  스윙할 때 배트와 공의 평균 거리 %.2f (0.38 이하면 안타 범위)\n", m/k }'

echo
echo "== 컨트롤러 연결 끊김 기록 =="
grep '^# serial lost' "$LOG" || echo "  없음"
