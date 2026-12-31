-----------
Subroutines
-----------

Author:
    Adriano dos Santos Fernandes <adrianosf at gmail.com>

Description:
    Support for PSQL subroutines (functions and procedures) inside functions, procedures, triggers
    and EXECUTE BLOCK. Subroutines are declared in the main routine and may be used from there or others subroutines.

Syntax:
    <declaration item> ::=
        DECLARE [VARIABLE] <variable name> <data type> [ = <value> ];
        |
        DECLARE [VARIABLE] CURSOR <cursor name> FOR (<query>);
        |
        <subroutine declaration>
        |
        <subroutine implementation>

    <subroutine declaration> ::=
        DECLARE FUNCTION <function name> [ (<input parameters>) ]
            RETURNS <data type>
            [ [ NOT ] DETERMINISTIC ] ;
        |
        DECLARE PROCEDURE <procedure name> [ (<input parameters>) ] [ RETURNS (<output parameters>) ] ;

    <subroutine implementation> ::=
        DECLARE FUNCTION <function name> [ (<input parameters>) ]
            RETURNS <data type>
            [ [ NOT ] DETERMINISTIC ]
        AS
            ...
        BEGIN
            ...
        END
        |
        DECLARE PROCEDURE <procedure name> [ (<input parameters>) ] [ RETURNS (<output parameters>) ]
        AS
            ...
        BEGIN
            ...
        END

Limitations:
    1) Subroutines may not be nested in another subroutine. They are only supported in the main
       routine.
    2) Since FB 6 subroutines may access explicit cursors declared in the main routine/block using
       OPEN, FETCH, CLOSE, cursor variables (<cursor>.<field>) and positioned UPDATE/DELETE
       (WHERE CURRENT OF). They share the cursor state with the main routine: opening, fetching
       or closing a cursor in a subroutine affects the same cursor seen by the main routine (and
       vice-versa), and changes made by positioned UPDATE/DELETE are seen in subsequent reads of
       the cursor variable in both. If the subroutine declares a cursor with the same name, it
       shadows the outer cursor.
       Usage of outer cursors in subroutines has these limitations:
       a) Only explicit cursors (DECLARE CURSOR) are accessible. Cursors of the main routine's
          FOR SELECT ... AS CURSOR are not.
       b) As OPEN, FETCH and CLOSE are not allowed inside IN AUTONOMOUS TRANSACTION blocks, a
          subroutine called (directly or indirectly) inside such a block raises a runtime error
          when it executes OPEN, FETCH or CLOSE of an outer cursor.
       c) A subroutine cannot open, fetch, close, read cursor variables of or do positioned
          UPDATE/DELETE with an outer cursor while that cursor is being opened or fetched,
          for example, when the subroutine is called in the cursor's query. Doing so
          raises the error "Cursor <name> cannot be used while it is being opened or fetched".
    3) Since FB 5 subroutines may use variables and parameters from the main routine/block.
    4) Variables and parameters that are accessed by subroutines may have a small performance
       penalty (even in the main routine) when being read.
    5) Subroutines of triggers may not directly reference the trigger's NEW and OLD contexts.
       Their values may be passed as parameters or assigned to variables of the trigger.
       Since FB 6, cursor variables (<cursor>.<field>) of trigger cursors whose select list
       references NEW or OLD may be used in subroutines.

Notes:
    1) Starting in FB 4, subroutines may be recursive or call others subroutines.

Examples:
    set term !;

    -- 1) Sub-procedures in execute block.

    execute block returns (name varchar(31))
    as
        declare procedure get_tables returns (table_name varchar(31))
        as
        begin
            for select rdb$relation_name
                  from rdb$relations
                  where rdb$view_blr is null
                  into table_name
            do
                suspend;
        end

        declare procedure get_views returns (view_name varchar(31))
        as
        begin
            for select rdb$relation_name
                  from rdb$relations
                  where rdb$view_blr is not null
                  into view_name
            do
                suspend;
        end
    begin
        for select table_name
              from get_tables
            union all
            select view_name
              from get_views
              into name
        do
            suspend;
    end!


    -- 2) Sub-function in a stored function.

    create or alter function func1 (n1 integer, n2 integer) returns integer
    as
        declare function subfunc (n1 integer, n2 integer) returns integer
        as
        begin
            return n1 + n2;
        end
    begin
        return subfunc(n1, n2);
    end!

    select func1(5, 6) from rdb$database!


    -- 3) Recursive sub-function in EXECUTE BLOCK.

    execute block returns (i integer, o integer)
    as
        -- Recursive function without forward declaration.
        declare function fibonacci(n integer) returns integer
        as
        begin
            if (n = 0 or n = 1) then
                return n;
            else
                return fibonacci(n - 1) + fibonacci(n - 2);
        end
    begin
        i = 0;

        while (i < 10)
        do
        begin
            o = fibonacci(i);
            suspend;
            i = i + 1;
        end
    end!


    -- 4) Example with forward declaration and parameter with default values.

    execute block returns (o integer)
    as
        -- Forward declaration of P1.
        declare procedure p1(i integer = 1) returns (o integer);

        -- Forward declaration of P2.
        declare procedure p2(i integer) returns (o integer);

        -- Implementation of P1 should not re-declare parameter default value.
        declare procedure p1(i integer) returns (o integer)
        as
        begin
            execute procedure p2(i) returning_values o;
        end

        declare procedure p2(i integer) returns (o integer)
        as
        begin
            o = i;
        end
    begin
        execute procedure p1 returning_values o;
        suspend;
    end!


    -- 5) Sub-procedure using a cursor of the main routine.

    execute block returns (name varchar(63))
    as
        declare c cursor for (
            select rdb$relation_name name
              from rdb$relations
              order by rdb$relation_name
        );

        declare procedure next_name returns (name varchar(63))
        as
        begin
            fetch c;

            if (row_count = 0) then
                name = null;
            else
                name = :c.name;
        end
    begin
        open c;

        while (true)
        do
        begin
            execute procedure next_name returning_values name;

            if (name is null) then
                leave;

            suspend;
        end

        close c;
    end!
