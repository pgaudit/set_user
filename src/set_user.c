/*
 * set_user.c
 *
 * Joe Conway <joe.conway@crunchydata.com>
 *
 * This code is released under the PostgreSQL license.
 *
 * Copyright 2015-2025 Crunchy Data Solutions, Inc.
 *
 * Permission to use, copy, modify, and distribute this software and its
 * documentation for any purpose, without fee, and without a written
 * agreement is hereby granted, provided that the above copyright notice
 * and this paragraph and the following two paragraphs appear in all copies.
 *
 * IN NO EVENT SHALL CRUNCHY DATA SOLUTIONS, INC. BE LIABLE TO ANY PARTY
 * FOR DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES,
 * INCLUDING LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
 * DOCUMENTATION, EVEN IF THE CRUNCHY DATA SOLUTIONS, INC. HAS BEEN ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * THE CRUNCHY DATA SOLUTIONS, INC. SPECIFICALLY DISCLAIMS ANY WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS FOR A PARTICULAR PURPOSE. THE SOFTWARE PROVIDED HEREUNDER IS
 * ON AN "AS IS" BASIS, AND THE CRUNCHY DATA SOLUTIONS, INC. HAS NO
 * OBLIGATIONS TO PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR
 * MODIFICATIONS.
 */
#include "postgres.h"

#include "pg_config.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/indexing.h"
#include "catalog/objectaccess.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "miscadmin.h"
#include "parser/parse_func.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/rel.h"
#include "utils/varlena.h"

#include "set_user.h"
#include "compatibility.h"

PG_MODULE_MAGIC_EXT(.name = "set_user", .version = EXTVERSION);

#define ALLOWLIST_WILDCARD	"*"
#define SUPERUSER_AUDIT_TAG	"AUDIT"

static ProcessUtility_hook_type prev_hook = NULL;
static object_access_hook_type next_object_access_hook;
static fmgr_hook_type next_fmgr_hook = NULL;

/* transaction handler */
static void set_user_xact_handler (XactEvent event, void *arg);

/* set_user transaction state */
typedef struct
{
	Oid userid;
	bool is_superuser;
	char *username;
	char *log_statement;
	const char *log_prefix;
	char *reset_token;
} SetUserXactState;

static SetUserXactState	*curr_state;
static SetUserXactState *pending_state;
static SetUserXactState	*prev_state;
static void set_user_free_state(SetUserXactState **state);

static bool is_reset = false;

static const char		   *su = "Superuser ";
static const char		   *nsu = "";

static bool Block_AS = false;
static bool Block_CP = false;
static bool Block_LS = false;
static char *SU_Allowlist = NULL;
static char *NOSU_TargetAllowlist = NULL;
static char *SU_AuditTag = NULL;
static bool exit_on_error = true;
static const char *set_config_proc_name = "set_config_by_name";
static List *set_config_oid_cache = NIL;

static void PostSetUserHook(bool is_reset, const char *newuser);
static void PU_hook(PlannedStmt *pstmt, const char *queryString,
					bool ReadOnlyTree, ProcessUtilityContext context,
					ParamListInfo params, QueryEnvironment *queryEnv,
					DestReceiver *dest, QueryCompletion *qc);

extern PGDLLEXPORT Datum set_user(PG_FUNCTION_ARGS);
void _PG_init(void);
void _PG_fini(void);

/* used to block set_config() */
static void set_user_object_access(ObjectAccessType access, Oid classId, Oid objectId, int subId, void *arg);
static void set_user_block_set_config(Oid functionId);
static void set_user_check_proc(HeapTuple procTup, Relation rel);
static void set_user_cache_proc(Oid functionId);

/* used to block function SET clauses */
static bool set_user_blocked_guc(const char *name);
static void set_user_check_set_clauses(List *options);
static void set_user_check_proconfig(Oid functionId, int elevel);
static void set_user_fmgr_hook(FmgrHookEventType event, FmgrInfo *flinfo, Datum *arg);

/*
 * set_user_token_equal
 *
 * Compare reset tokens in constant time so the comparison does not leak the
 * stored token through timing. The token length is not considered secret.
 */
static bool
set_user_token_equal(const char *token1, const char *token2)
{
	size_t		len = strlen(token1);

	if (strlen(token2) != len)
		return false;

	return timingsafe_bcmp(token1, token2, len) == 0;
}

/*
 * check_user_allowlist
 *
 * Check if user is contained by allowlist
 *
 */
static bool
check_user_allowlist(Oid userId, const char *allowlist)
{
	char	   *rawstring = NULL;
	List	   *elemlist;
	ListCell   *l;
	bool		result = false;

	if (allowlist == NULL || allowlist[0] == '\0')
		return false;

	rawstring = pstrdup(allowlist);

	/* Parse string into list of identifiers */
	if (!SplitIdentifierString(rawstring, ',', &elemlist))
	{
		/* syntax error in list */
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("invalid syntax in parameter")));
	}

	/* Allow all users to escalate if allowlist is a solo wildcard character. */
	if (list_length(elemlist) == 1)
	{
		char	   *first_elem = NULL;

		first_elem = (char *) linitial(elemlist);
		if (pg_strcasecmp(first_elem, ALLOWLIST_WILDCARD) == 0)
			return true;
	}

	/*
	 * Check whole allowlist to see if it contains the current username and no
	 * wildcard character. Throw an error if the allowlist contains both.
	 */
	foreach(l, elemlist)
	{
		char	   *elem = (char *) lfirst(l);

		if (elem[0] == '+')
		{
			Oid roleId;
			roleId = get_role_oid(elem + 1, false);

			/*
			 * Check to see if userId is contained by group role in allowlist.
			 * Do not overwrite a match from a prior entry.
			 */
			if (has_privs_of_role(userId, roleId))
				result = true;
		}
		else
		{
			/*
			 * Role names are case-sensitive so use an exact comparison.
			 * SplitIdentifierString() has already downcased unquoted names.
			 */
			if (strcmp(elem, GetUserNameFromId(userId, false)) == 0)
				result = true;
			else if(pg_strcasecmp(elem, ALLOWLIST_WILDCARD) == 0)
				/* No explicit usernames intermingled with wildcard. */
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("invalid syntax in parameter"),
						 errhint("Either remove users from set_user.superuser_allowlist "
								 "or remove the wildcard character \"%s\". The allowlist "
								 "cannot contain both.",
								 ALLOWLIST_WILDCARD)));
		}
	}
	return result;
}

/*
 * Return the oid of the tuple based on the provided catalogID
 */
 static Oid
 heap_tuple_get_oid(HeapTuple tuple, Oid catalogID)
 {
	switch (catalogID)
	{
		case ProcedureRelationId:
			return ((Form_pg_proc) GETSTRUCT(tuple))->oid;
			break;

		case AuthIdRelationId:
			return ((Form_pg_authid) GETSTRUCT(tuple))->oid;
			break;

		default:
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					errmsg("set_user: invalid relation ID provided")));
			return 0;
	}
 }

/*
 * Similar to SET ROLE but with added logging and some additional
 * control over allowed actions
 *
 */
PG_FUNCTION_INFO_V1(set_user);
Datum
set_user(PG_FUNCTION_ARGS)
{
	bool				argisnull = PG_ARGISNULL(0);
	int					nargs = PG_NARGS();
	HeapTuple			roleTup;
	MemoryContext		oldcontext = NULL;
	bool				is_token = false;
	bool				is_privileged = false;

	/*
	 * Disallow `set_user()` inside a transaction block. The
	 * semantics are too strange, and I cannot think of a
	 * good use case where it would make sense anyway.
	 * Perhaps one day we will need to rethink this...
	 */
	if (IsTransactionBlock())
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set_user: \"set_user()\" not allowed within transaction block"),
				 errhint("Use \"set_user()\" outside transaction block instead.")));
	}

	/*
	 * set_user(non_null_arg text)
	 *
	 * Might be set_user(username) but might also be set_user(reset_token).
	 * The former case we need to switch user normally, the latter is a
	 * reset with token provided. We need to determine which one we have.
	 */
	if (nargs == 1 && !argisnull)
	{
		Oid				funcOid = fcinfo->flinfo->fn_oid;
		HeapTuple		procTup;
		Form_pg_proc	procStruct;
		char		   *funcname;

		/* Lookup the pg_proc tuple by Oid */
		procTup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcOid));
		if (!HeapTupleIsValid(procTup))
			elog(ERROR, "cache lookup failed for function %u", funcOid);

		procStruct = (Form_pg_proc) GETSTRUCT(procTup);
		if (!procStruct)
		{
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("set_user: function lookup failed for %u", funcOid)));
		}

		funcname = pstrdup(NameStr(procStruct->proname));
		ReleaseSysCache(procTup);

		if (strcmp(funcname, "reset_user") == 0)
		{
			is_reset = true;
			is_token = true;
		}

		if (strcmp(funcname, "set_user_u") == 0)
			is_privileged = true;
	}
	/*
	 * set_user() or set_user(NULL) ==> always a reset
	 */
	else if (nargs == 0 || (nargs == 1 && argisnull))
		is_reset = true;

	/* Switch to a persistent memory context to store state */
	oldcontext = MemoryContextSwitchTo(TopMemoryContext);

	/* Need to pfree in the case of a reset with no initial set */
	pending_state = palloc0(sizeof(SetUserXactState));
	if ((nargs == 1 && !is_reset) || nargs == 2)
	{
		/* we are setting a new user */
		if (prev_state != NULL && prev_state->userid != InvalidOid)
		{
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("must reset previous user prior to setting again")));
		}

		pending_state->username = text_to_cstring(PG_GETARG_TEXT_PP(0));

		/* with 2 args, the caller wants to specify a reset token */
		if (nargs == 2)
		{
			/* this should never be NULL but just in case */
			if (PG_ARGISNULL(1))
			{
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("set_user: NULL reset_token not valid")));
			}

			/*capture the reset token */
			pending_state->reset_token = text_to_cstring(PG_GETARG_TEXT_PP(1));
		}

		/* Look up the username */
		roleTup = SearchSysCache1(AUTHNAME, PointerGetDatum(pending_state->username));
		if (!HeapTupleIsValid(roleTup))
			elog(ERROR, "role \"%s\" does not exist", pending_state->username);

		pending_state->userid = heap_tuple_get_oid(roleTup, AuthIdRelationId);
		pending_state->is_superuser = ((Form_pg_authid) GETSTRUCT(roleTup))->rolsuper;
		ReleaseSysCache(roleTup);

		if (pending_state->is_superuser)
		{
			if (!is_privileged)
				/* can only escalate with set_user_u */
				ereport(ERROR,
						(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						 errmsg("switching to superuser not allowed"),
						 errhint("Use \'set_user_u\' to escalate.")));
			else if (!check_user_allowlist(GetUserId(), SU_Allowlist))
				/* check superuser allowlist*/
				ereport(ERROR,
						(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						 errmsg("switching to superuser not allowed"),
						 errhint("Add current user to set_user.superuser_allowlist.")));
		}
		else if(!check_user_allowlist(pending_state->userid, NOSU_TargetAllowlist))
		{
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("switching to role is not allowed"),
					 errhint("Add target role to set_user.nosuperuser_target_allowlist.")));
		}

		/* Keep track of current state */
		if (curr_state == NULL)
		{
			curr_state = palloc0(sizeof(SetUserXactState));
			curr_state->log_statement = pstrdup(GetConfigOption("log_statement", false, false));
			curr_state->log_prefix = pstrdup(GetConfigOption("log_line_prefix", true, false));
			curr_state->reset_token = pending_state->reset_token;
			curr_state->userid = GetUserId();
			curr_state->username = GetUserNameFromId(curr_state->userid, false);
			curr_state->is_superuser = superuser_arg(curr_state->userid);
		}

		if (pending_state->is_superuser && Block_LS)
		{
			pending_state->log_prefix = NULL;

			/*
			 * Add a custom AUDIT tag to postgresql.conf setting
			 * 'log_line_prefix' so log statements are tagged for easy
			 * filtering.
			 */
			if (curr_state->log_prefix)
				pending_state->log_prefix = psprintf("%s%s: ", curr_state->log_prefix, SU_AuditTag);
			else
				pending_state->log_prefix = pstrdup(SU_AuditTag);

			/*
			 * Force logging of everything if block_log_statement is true
			 * and we are escalating to superuser. If not escalating to superuser the
			 * caller could always set log_statement to all prior to using set_user,
			 * and ensure Block_LS is true.
			 */
			pending_state->log_statement = pstrdup("all");
		}
	}
	else if (is_reset)
	{
		/*
		 * set_user not active. No need to change pending state here.
		 * The xact handler has no state to process. Just reset the
		 * `is_reset` flag and return success.
		 */
		if (prev_state == NULL || prev_state->userid == InvalidOid)
		{
			is_reset = false;
			set_user_free_state(&pending_state);
			PG_RETURN_TEXT_P(cstring_to_text("OK"));
		}

		/* Enforce token comparison if the reset_token is set */
		if (prev_state->reset_token)
		{
			if (!is_token)
			{
				ereport(ERROR,
						(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						 errmsg("reset token required but not provided")));
			}

			pending_state->reset_token = text_to_cstring(PG_GETARG_TEXT_PP(0));
			if (!set_user_token_equal(prev_state->reset_token,
									  pending_state->reset_token))
			{
				ereport(ERROR,
						(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("incorrect reset token provided")));
			}
		}

		/* store old state as pending */
		pending_state->userid = prev_state->userid;
		pending_state->username = GetUserNameFromId(prev_state->userid, false);
		pending_state->log_statement = prev_state->log_statement;
		pending_state->log_prefix = prev_state->log_prefix;
		pending_state->is_superuser = superuser_arg(prev_state->userid);
	}
	else
		/* should not happen */
		elog(ERROR, "unexpected argument combination");

	MemoryContextSwitchTo(oldcontext);
	PG_RETURN_TEXT_P(cstring_to_text("OK"));
}

/*
 * set_user_free_state
 *
 * Convenience function for cleaning up transaction state struct.
 */
static void
set_user_free_state(SetUserXactState **state)
{
	if (*state != NULL)
	{
		(*state)->userid = InvalidOid;
		pfree(*state);
		*state = NULL;
	}
}

/*
 * set_user_xact_handler
 *
 * Keeps track of variables managed by set_user and ensures proper state during
 * transaction ABORT.
 */
static void
set_user_xact_handler (XactEvent event, void *arg)
{
	MemoryContext oldcontext = NULL;

	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
			if (pending_state == NULL || curr_state == NULL)
				return;

			oldcontext = MemoryContextSwitchTo(TopMemoryContext);
			elog(LOG, "%sRole %s transitioning to %sRole %s",
				  curr_state->is_superuser ? su : nsu,
				  curr_state->username,
				  pending_state->is_superuser ? su : nsu,
				  pending_state->username);

			/* Do the actual work */
			SetCurrentRoleId(pending_state->userid, pending_state->is_superuser);
			PostSetUserHook(is_reset, pending_state->username);

			/* Update GUCs */
			SetConfigOption("log_statement", pending_state->log_statement, PGC_SUSET, PGC_S_SESSION);
			SetConfigOption("log_line_prefix", pending_state->log_prefix, PGC_POSTMASTER, PGC_S_SESSION);

			/* start fresh */
			if (is_reset)
			{
				set_user_free_state(&pending_state);
				set_user_free_state(&curr_state);
				set_user_free_state(&prev_state);

				/* always clear is_reset after we've processed it */
				is_reset = false;
			}
			else
			{
				prev_state = palloc0(sizeof(SetUserXactState));
				memcpy(prev_state, curr_state, sizeof(SetUserXactState));
				set_user_free_state(&curr_state);

				curr_state = palloc0(sizeof(SetUserXactState));
				memcpy(curr_state, pending_state, sizeof(SetUserXactState));
				set_user_free_state(&pending_state);
			}

			MemoryContextSwitchTo(oldcontext);
			break;
		case XACT_EVENT_ABORT:
			set_user_free_state(&pending_state);
			is_reset = false;
			break;
		default:
			break;
	}
}

void
_PG_init(void)
{
	DefineCustomBoolVariable("set_user.block_alter_system",
							 "Block ALTER SYSTEM commands",
							 NULL, &Block_AS, true, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomBoolVariable("set_user.block_copy_program",
							 "Blocks COPY PROGRAM commands",
							 NULL, &Block_CP, true, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomBoolVariable("set_user.block_log_statement",
							 "Blocks \"SET log_statement\" commands",
							 NULL, &Block_LS, true, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomStringVariable("set_user.nosuperuser_target_allowlist",
							 "List of roles that can be an argument to set_user",
							 NULL, &NOSU_TargetAllowlist, ALLOWLIST_WILDCARD, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomStringVariable("set_user.superuser_allowlist",
							 "Allows a list of users to use set_user_u for superuser escalation",
							 NULL, &SU_Allowlist, ALLOWLIST_WILDCARD, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomStringVariable("set_user.superuser_audit_tag",
							 "Set custom tag for superuser audit escalation",
							 NULL, &SU_AuditTag, SUPERUSER_AUDIT_TAG, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	DefineCustomBoolVariable("set_user.exit_on_error",
							 "Exit backend process on ERROR during set_session_auth()",
							 NULL, &exit_on_error, true, PGC_SIGHUP,
							 0, NULL, NULL, NULL);

	/* Install hook */
	prev_hook = ProcessUtility_hook;
	ProcessUtility_hook = PU_hook;

	/* Object access hook */
	next_object_access_hook = object_access_hook;
	object_access_hook = set_user_object_access;

	/* Function manager hook */
	next_fmgr_hook = fmgr_hook;
	fmgr_hook = set_user_fmgr_hook;

	RegisterXactCallback(set_user_xact_handler, NULL);
}

void
_PG_fini(void)
{
	ProcessUtility_hook = prev_hook;
	fmgr_hook = next_fmgr_hook;
}

/*
 * PU_hook
 *
 * ProcessUtility hook that blocks restricted utility statements while a
 * set_user() transition is active.
 */
static void
PU_hook(PlannedStmt *pstmt, const char *queryString, bool ReadOnlyTree,
		ProcessUtilityContext context, ParamListInfo params,
		QueryEnvironment *queryEnv, DestReceiver *dest, QueryCompletion *qc)
{
	/* if set_user has been used to transition, enforce set_user GUCs */
	if (curr_state != NULL && curr_state->userid != InvalidOid)
	{
		switch (nodeTag((Node *) pstmt->utilityStmt))
		{
			case T_AlterSystemStmt:
				if (Block_AS)
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("ALTER SYSTEM blocked by set_user config")));
				break;
			case T_CopyStmt:
				if (((CopyStmt *)pstmt->utilityStmt)->is_program && Block_CP)
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("COPY PROGRAM blocked by set_user config")));
				break;
			case T_VariableSetStmt:
			{
				VariableSetStmt *vstmt = (VariableSetStmt *) pstmt->utilityStmt;

				/*
				 * RESET ALL would reset log_statement so block it. RESET ALL
				 * has a NULL name so check the kind before comparing the name.
				 */
				if (vstmt->kind == VAR_RESET_ALL)
				{
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("\"RESET ALL\" blocked by set_user"),
							 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
				}

				/*
				 * No other kind should have a NULL name. Error rather than
				 * allow a statement that cannot be checked.
				 */
				if (vstmt->name == NULL)
					elog(ERROR, "unexpected NULL name in VariableSetStmt");

				/*
				 * GUC names are case-insensitive: SET "Role" = 'none'
				 * changes the role just like SET ROLE NONE does.
				 */
				if ((pg_strcasecmp(vstmt->name, "log_statement") == 0) &&
					Block_LS)
				{
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("\"SET log_statement\" blocked by set_user config")));
				}
				else if ((pg_strcasecmp(vstmt->name, "role") == 0))
				{
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("\"SET/RESET ROLE\" blocked by set_user"),
							 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
				}
				else if ((pg_strcasecmp(vstmt->name, "session_authorization") == 0))
				{
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("\"SET/RESET SESSION AUTHORIZATION\" blocked by set_user"),
							 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
				}
				break;
			}
			case T_CreateFunctionStmt:
				/*
				 * The SET clauses of a function are applied while its body
				 * is validated, and again whenever it is called, without
				 * passing through this hook. See set_user_check_proconfig().
				 */
				set_user_check_set_clauses(((CreateFunctionStmt *) pstmt->utilityStmt)->options);
				break;
			case T_AlterFunctionStmt:
				set_user_check_set_clauses(((AlterFunctionStmt *) pstmt->utilityStmt)->actions);
				break;
			case T_DiscardStmt:
				/*
				 * DISCARD ALL resets session_authorization, which also resets
				 * the role. The session would revert to the original role
				 * without checking the reset token or logging the transition
				 * so block it. Other DISCARD variants do not change the role.
				 */
				if (((DiscardStmt *) pstmt->utilityStmt)->target == DISCARD_ALL)
				{
					ereport(ERROR,
							(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							 errmsg("\"DISCARD ALL\" blocked by set_user"),
							 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
				}
				break;
			default:
				break;
		}
	}

	/*
	 * Now pass-off handling either to the previous ProcessUtility hook
	 * or to the standard ProcessUtility.
	 */
	if (prev_hook)
	{
		prev_hook(pstmt, queryString, ReadOnlyTree, context, params, queryEnv,
				  dest, qc);
	}
	else
	{
		standard_ProcessUtility(pstmt, queryString, ReadOnlyTree, context,
								params, queryEnv, dest, qc);
	}
}

/*
 * PostSetUserHook
 *
 * Handler for set_user post hooks
 */
void
PostSetUserHook(bool is_reset, const char *username)
{
	List		  **hooks_queue;
	ListCell	   *hooks_entry = NULL;

	hooks_queue = (List **) find_rendezvous_variable(SET_USER_HOOKS_KEY);
	foreach (hooks_entry, *hooks_queue)
	{
		SetUserHooks	**post_hooks = (SetUserHooks **) lfirst(hooks_entry);
		if (post_hooks)
		{
			if (!is_reset && (*post_hooks)->post_set_user)
			{
				(*post_hooks)->post_set_user(username);
			}
			else if ((*post_hooks)->post_reset_user)
			{
				(*post_hooks)->post_reset_user();
			}
		}
	}
}

/*
 * Similar to SET SESSION AUTHORIZATION, except:
 *
 * 1. does not require superuser (GRANTable)
 * 2. does not allow switching to a superuser
 * 3. does not allow reset/switching back
 * 4. Can be configured to throw FATAL/exit for all ERRORs
 */
PG_FUNCTION_INFO_V1(set_session_auth);
Datum
set_session_auth(PG_FUNCTION_ARGS)
{
	bool orig_exit_on_err = ExitOnAnyError;
#if NO_ASSERT_AUTH_UID_ONCE
	char		   *newuser = text_to_cstring(PG_GETARG_TEXT_PP(0));
	HeapTuple		roleTup;
	bool			NewUser_is_superuser = false;

	ExitOnAnyError = exit_on_error;

	/* Look up the username */
	roleTup = SearchSysCache1(AUTHNAME, PointerGetDatum(newuser));
	if (!HeapTupleIsValid(roleTup))
		elog(ERROR, "role \"%s\" does not exist", newuser);

	NewUser_is_superuser = ((Form_pg_authid) GETSTRUCT(roleTup))->rolsuper;
	ReleaseSysCache(roleTup);

	/* cannot escalate to superuser */
	if (NewUser_is_superuser)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("switching to superuser not allowed"),
				 errhint("Use \'set_user_u\' to escalate.")));

	_InitializeSessionUserId(newuser, InvalidOid);
#else
	ExitOnAnyError = exit_on_error;
	elog(ERROR, "Assert build disables set_session_auth()");
#endif

	ExitOnAnyError = orig_exit_on_err;
	PG_RETURN_TEXT_P(cstring_to_text("OK"));
}

/*
 * set_user_object_access
 *
 * Add some extra checking of bypass functions using the object access hook.
 *
 */
static void
set_user_object_access (ObjectAccessType access, Oid classId, Oid objectId, int subId, void *arg)
{
	/* Process the next object_access_hook before continuing */
	if (next_object_access_hook)
	{
		(*next_object_access_hook)(access, classId, objectId, subId, arg);
	}

	/* If set_user has been used to transition, enforce `set_config` block. */
	if (curr_state != NULL && curr_state->userid != InvalidOid)
	{
		switch (access)
		{
			case OAT_FUNCTION_EXECUTE:
			{
				/* Update the `set_config` Oid cache if necessary. */
				set_user_cache_proc(InvalidOid);

				/* Now see if this function is blocked */
				set_user_block_set_config(objectId);

				/* Block functions that SET role or session_authorization */
				set_user_check_proconfig(objectId, ERROR);
				break;
			}
			case OAT_POST_ALTER:
			case OAT_POST_CREATE:
			{
				if (classId == ProcedureRelationId)
				{
					set_user_cache_proc(objectId);
				}
				break;
			}
			default:
				break;
		}
	}
}

/*
 * set_user_block_set_config
 *
 * Error out if the provided functionId is in the `set_config_procs` cache.
 */
static void
set_user_block_set_config(Oid functionId)
{
	MemoryContext	ctx;

	/* This is where we store the set_config Oid cache. */
	ctx = MemoryContextSwitchTo(CacheMemoryContext);

	/* Check the cache for the current function Oid */
	if (list_member_oid(set_config_oid_cache, functionId))
	{
		ObjectAddress	object;
		char		*funcname = NULL;

		object.classId = ProcedureRelationId;
		object.objectId = functionId;
		object.objectSubId = 0;

		funcname = getObjectIdentity(&object, false);
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("\"%s\" blocked by set_user", funcname),
				 errhint("Use \"SET\" syntax instead.")));
	}

	MemoryContextSwitchTo(ctx);
}

/*
 * set_user_check_proc
 *
 * Check the specified HeapTuple to see if its `prosrc` attribute matches
 * `set_config_by_name`. Update the cache as appropriate:
 *
 * 1) Add to the cache if it's not there but `prosrc` matches.
 *
 * 2) Remove from the cache if it's present and no longer matches.
 */
static void
set_user_check_proc(HeapTuple procTup, Relation rel)
{
	MemoryContext		ctx;
	Datum				prosrcdatum;
	bool				isnull;
	Oid					procoid;

	/* For function metadata (Oid) */
	procoid = heap_tuple_get_oid(procTup, ProcedureRelationId);

	/* Figure out the underlying function */
	prosrcdatum = heap_getattr(procTup, Anum_pg_proc_prosrc, RelationGetDescr(rel), &isnull);
	if (isnull)
	{
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("set_user: null prosrc for function %u", procoid)));
	}

	/*
	 * The Oid cache is as good as the underlying cache context, so store it
	 * there.
	 */
	ctx = MemoryContextSwitchTo(CacheMemoryContext);

	/* Make sure the Oid cache is up-to-date */
	if (strcmp(TextDatumGetCString(prosrcdatum), set_config_proc_name) == 0)
	{
		set_config_oid_cache = list_append_unique_oid(set_config_oid_cache, procoid);
	}
	else if (list_member_oid(set_config_oid_cache, procoid))
	{
		set_config_oid_cache = list_delete_oid(set_config_oid_cache, procoid);
	}

	MemoryContextSwitchTo(ctx);
}

/*
 * set_user_cache_proc
 *
 * This function has two modes of operation, based on the provided argument:
 *
 * 1) `functionId` is not set (InvalidOid) - scan all procedures to
 * initialize a list of function Oids which call `set_config_by_name()` under the
 * hood.
 *
 * 2) `functionId` is a valid Oid - grab the syscache entry for the provided
 * Oid to inspect `prosrc` attribute and determine whether it should be in the
 * `set_config_oid_cache` list.
 */
static void
set_user_cache_proc(Oid functionId)
{
	HeapTuple		procTup;
	Relation		rel;
	SysScanDesc		sscan;
	/* Defaults for full catalog scan */
	Oid				indexId = InvalidOid;
	bool			indexOk = false;
	Snapshot		snapshot = NULL;
	int				nkeys = 0;
	ScanKeyData		skey;

	/*
	 * If checking the cache for a specific function Oid, we need to narrow the heap
	 * scan by setting a scan key and some other data.
	 */
	if (functionId != InvalidOid)
	{
		indexId = ProcedureOidIndexId;
		indexOk = true;
		snapshot = SnapshotSelf;
		nkeys = 1;
		ScanKeyInit(&skey, Anum_pg_proc_oid, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(functionId));
	}
	else if (set_config_oid_cache != NIL)
	{
		/* No need to re-initialize the cache. We've already been here. */
		return;
	}

	/* Go ahead and do the work */
	PG_TRY();
	{
		rel = table_open(ProcedureRelationId, AccessShareLock);
		sscan = systable_beginscan(rel, indexId, indexOk, snapshot, nkeys, &skey);

		/*
		 * InvalidOid implies complete heap scan to initialize the
		 * set_config cache.
		 *
		 * If we have a scankey, this should only match one item.
		 */
		while (HeapTupleIsValid(procTup = systable_getnext(sscan)))
		{
			set_user_check_proc(procTup, rel);
		}
	}
	PG_CATCH();
	{
		systable_endscan(sscan);
		table_close(rel, NoLock);

		PG_RE_THROW();
	}
	PG_END_TRY();

	systable_endscan(sscan);
	table_close(rel, NoLock);
}

/*
 * set_user_blocked_guc
 *
 * Return true if the named parameter must not be changed by a function SET
 * clause while set_user is active. These are the same parameters the
 * ProcessUtility hook blocks for plain SET/RESET. GUC names are
 * case-insensitive, so match them the way guc.c does.
 */
static bool
set_user_blocked_guc(const char *name)
{
	if (name == NULL)
		return false;

	if (pg_strcasecmp(name, "role") == 0 ||
		pg_strcasecmp(name, "session_authorization") == 0)
		return true;

	if (Block_LS && pg_strcasecmp(name, "log_statement") == 0)
		return true;

	return false;
}

/*
 * set_user_check_set_clauses
 *
 * Error out if the options of a CREATE/ALTER FUNCTION or PROCEDURE statement
 * contain a SET clause for a blocked parameter. CREATE FUNCTION applies the
 * SET clauses while running the language validator, so the function does not
 * even have to be called to change the role.
 */
static void
set_user_check_set_clauses(List *options)
{
	ListCell   *lc;

	foreach(lc, options)
	{
		DefElem	   *defel = (DefElem *) lfirst(lc);
		VariableSetStmt *sstmt;

		if (strcmp(defel->defname, "set") != 0)
			continue;

		sstmt = (VariableSetStmt *) defel->arg;

		/* Removing a SET clause is harmless */
		if (sstmt->kind == VAR_RESET || sstmt->kind == VAR_RESET_ALL)
			continue;

		if (set_user_blocked_guc(sstmt->name))
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("function SET clause for parameter \"%s\" blocked by set_user",
							sstmt->name),
					 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
	}
}

/*
 * set_user_check_proconfig
 *
 * Report at elevel if the given function has a SET clause for a blocked
 * parameter.
 *
 * Function SET clauses are applied by fmgr_security_definer() and never pass
 * through the ProcessUtility hook. SET role = 'none' or SET
 * session_authorization = '<original role>' would make the function run as
 * the original role without the reset token and without an audit log entry.
 * Worse, since set_user switches roles with SetCurrentRoleId() rather than
 * through the "role" GUC, restoring the GUC when the function exits (or when
 * the transaction aborts) leaves the session as the original role for good.
 */
static void
set_user_check_proconfig(Oid functionId, int elevel)
{
	HeapTuple	procTup;
	Datum		proconfig;
	bool		isnull;
	char	   *blocked = NULL;

	procTup = SearchSysCache1(PROCOID, ObjectIdGetDatum(functionId));
	if (!HeapTupleIsValid(procTup))
		return;

	proconfig = SysCacheGetAttr(PROCOID, procTup, Anum_pg_proc_proconfig, &isnull);
	if (!isnull)
	{
		Datum	   *elems;
		int			nelems;
		int			i;

		/* text has typlen -1, typbyval false and typalign 'i' */
		deconstruct_array(DatumGetArrayTypeP(proconfig), TEXTOID, -1, false,
						  TYPALIGN_INT, &elems, NULL, &nelems);

		for (i = 0; i < nelems && blocked == NULL; i++)
		{
			char	   *name;
			char	   *value;

			ParseLongOption(TextDatumGetCString(elems[i]), &name, &value);
			if (set_user_blocked_guc(name))
				blocked = name;
		}
	}

	ReleaseSysCache(procTup);

	if (blocked != NULL)
		ereport(elevel,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("function \"%s\" with SET clause for parameter \"%s\" blocked by set_user",
						get_func_name(functionId), blocked),
				 errhint("Use \"SELECT set_user();\" or \"SELECT reset_user();\" instead.")));
}

/*
 * set_user_fmgr_hook
 *
 * Backstop for set_user_check_proconfig() on call paths that do not invoke
 * the object access hook first, such as trigger functions.
 *
 * By the time FHET_START is called the function's SET clauses have already
 * been applied, so the role has already changed. Raising ERROR here is not
 * enough: the abort restores the "role" GUC, which puts the session back to
 * the original role, the same as a normal exit from the function. Terminate
 * the session instead.
 */
static void
set_user_fmgr_hook(FmgrHookEventType event, FmgrInfo *flinfo, Datum *arg)
{
	if (event == FHET_START &&
		curr_state != NULL && curr_state->userid != InvalidOid)
		set_user_check_proconfig(flinfo->fn_oid, FATAL);

	if (next_fmgr_hook)
		(*next_fmgr_hook) (event, flinfo, arg);
}
