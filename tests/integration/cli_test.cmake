function(check_cli expected_status expected_output expected_error)
    execute_process(COMMAND "${CLI}" ${ARGN}
        RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT "${status}" STREQUAL "${expected_status}")
        message(FATAL_ERROR "stratum ${ARGN} returned ${status}, expected ${expected_status}\n${error}")
    endif()
    if(NOT "${output}" STREQUAL "${expected_output}")
        message(FATAL_ERROR "stratum ${ARGN} stdout differs\nExpected: [${expected_output}]\nActual: [${output}]")
    endif()
    string(FIND "${error}" "${expected_error}" found)
    if(found EQUAL -1 OR (expected_error STREQUAL "" AND NOT error STREQUAL ""))
        message(FATAL_ERROR "stratum ${ARGN} unexpected stderr: [${error}]")
    endif()
endfunction()

set(transactions "${DATASET_DIR}/transactions.csv")
set(schema "transaction_id:int64,country:string,amount:double,year:int64")
set(header "transaction_id\tcountry\tamount\tyear\n")
check_cli(0 "stratum 0.3.0\n" "" --version)
check_cli(0 "Rows: 4\nColumns: 4\ntransaction_id\tstring\ncountry\tstring\namount\tstring\nyear\tstring\n" ""
    inspect "${transactions}")
check_cli(0 "Rows: 4\nColumns: 4\ntransaction_id\tint64\ncountry\tstring\namount\tdouble\nyear\tint64\n" ""
    inspect "${transactions}" --schema "${schema}")
check_cli(0 "${header}1\tItaly\t120.50\t2026\n2\tSpain\t250.00\t2026\n3\tGermany\t80.25\t2026\n4\tItaly\t300.00\t2026\n" ""
    preview "${transactions}" --limit 10)
check_cli(0 "${header}1\tItaly\t120.5\t2026\n" ""
    preview "${transactions}" --limit 1 --schema "${schema}")
check_cli(0 "${header}" "" preview "${transactions}" --limit 0)
check_cli(0 "id\tname\n1\tCádiz, \"Spain\"\n2\tline one\\r\\nline two\n3\t\n" ""
    preview "${FIXTURES_DIR}/quoted-crlf.csv")
check_cli(1 "" "record 2: expected 2 fields, found 3" inspect "${FIXTURES_DIR}/extra-field.csv")
check_cli(1 "" "cannot open CSV file" inspect "${FIXTURES_DIR}/no-such-file.csv")
check_cli(1 "" "expected 1 columns in the header" inspect "${transactions}" --schema "id:int64")
check_cli(2 "" "--limit expects a nonnegative integer" preview "${transactions}" --limit -1)
check_cli(2 "" "unexpected, repeated, or incomplete option" inspect "${transactions}" --limit 10)
check_cli(2 "" "unknown schema type" inspect "${transactions}" --schema "id:integer")
check_cli(2 "" "duplicate column name" inspect "${transactions}" --schema "id:int64,id:double")
check_cli(2 "" "Usage:" query "SELECT * FROM transactions")
check_cli(0 "\"name\",\"number\"\n\"hello, \"\"SQL\"\"\",9\n" "" sql --db :memory: --csv
    "SELECT 'hello, \"SQL\"' AS name, 9 AS number")
check_cli(0 "total\n2\n" "" sql --db :memory: "SELECT 2 AS total")
