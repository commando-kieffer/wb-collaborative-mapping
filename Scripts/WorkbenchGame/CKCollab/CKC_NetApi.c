#ifdef WORKBENCH
//! Workbench NET API entry point used by the client process ("APIFunc": "CKC_Sync")
class CKC_SyncRequest : JsonApiStruct
{
	int input;

	void CKC_SyncRequest()
	{
		RegV("input");
	}
}

//------------------------------------------------------------------------------------------------
class CKC_SyncResponse : JsonApiStruct
{
	int ckc;
	string dir;
	string status;
	string message;

	void CKC_SyncResponse()
	{
		RegV("ckc");
		RegV("dir");
		RegV("status");
		RegV("message");
	}
}

//------------------------------------------------------------------------------------------------
class CKC_Sync : NetApiHandler
{
	//------------------------------------------------------------------------------------------------
	override JsonApiStruct GetRequest()
	{
		return new CKC_SyncRequest();
	}

	//------------------------------------------------------------------------------------------------
	override JsonApiStruct GetResponse(JsonApiStruct request)
	{
		CKC_SyncRequest call = CKC_SyncRequest.Cast(request);
		CKC_SyncResponse response = new CKC_SyncResponse();
		response.ckc = 1;
		response.dir = CKC_Session.GetDirectory();
		response.status = "ok";

		if (call.input == 1 && !CKC_Session.Exchange(response.message))
			response.status = "error";

		return response;
	}
}
#endif // WORKBENCH
